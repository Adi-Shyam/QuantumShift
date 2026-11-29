#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include "eqs_types.h"

char LICENSE[] SEC("license") = "Dual BSD/GPL";

#define MIN_QUANTUM_NS (2 * 1000000ULL)
#define MAX_QUANTUM_NS (20 * 1000000ULL)
#define QUANTUM_STEP_NS (2 * 1000000ULL)
#define DEFAULT_QUANTUM_NS (4 * 1000000ULL)

/*
 * NOTE: do NOT #define SCX_DSQ_GLOBAL here. vmlinux.h already has it in
 * enum scx_dsq_id_flags as (1ULL << 63) | 1 (a "builtin" DSQ). The old
 * `#define SCX_DSQ_GLOBAL 0ULL` overrode it with 0, which the kernel treats as
 * SCX_DSQ_INVALID. That made every dispatch an error, and sched_ext unloaded the scheduler.
 */

struct eqs_task_state {
    u64 current_quantum_ns;
};

/* Task local storage to hold the process's current quantum */
struct {
    __uint(type, BPF_MAP_TYPE_TASK_STORAGE);
    __uint(map_flags, BPF_F_NO_PREALLOC);
    __type(key, int);
    __type(value, struct eqs_task_state);
} eqs_state_map SEC(".maps");

/* Ringbuffer to send events to user-space */
struct {
    __uint(type, BPF_MAP_TYPE_RINGBUF);
    __uint(max_entries, 256 * 1024);
} rb SEC(".maps");

/*
 * Last CPU each thread ran on, to count migrations. LRU so that entries for
 * dead threads get evicted; the old plain HASH filled up after 10240 threads and
 * then silently stopped tracking new ones.
 */
struct {
    __uint(type, BPF_MAP_TYPE_LRU_HASH);
    __uint(max_entries, 10240);
    __type(key, u32);   /* TID */
    __type(value, u32); /* CPU */
} prev_cpu_map SEC(".maps");

/*
 * Why the scheduler exited (filled by eqs_exit). sched_ext can unload a BPF
 * scheduler at any time (bad DSQ id, watchdog stall, sysrq-S); the daemon reads
 * these from .bss so the reason isn't hidden in dmesg.
 */
s32 exit_kind;
char exit_reason[EQS_EXIT_STR_LEN];
char exit_msg[EQS_EXIT_STR_LEN];

/*
 * Insert kfunc, compatible across kernels. 6.12 calls it scx_bpf_dispatch, 6.13
 * renamed it scx_bpf_dsq_insert, and later kernels make it return bool. Each one
 * is a __weak ksym, so libbpf resolves the variant this kernel has (it ignores the
 * ___vN suffix and checks the type) and leaves the others NULL. This is the same
 * pattern as compat.bpf.h in the sched-ext/scx repo.
 */
bool scx_bpf_dsq_insert___v2(struct task_struct *p, u64 dsq_id, u64 slice, u64 enq_flags) __ksym __weak;
void scx_bpf_dsq_insert___v1(struct task_struct *p, u64 dsq_id, u64 slice, u64 enq_flags) __ksym __weak;
void scx_bpf_dispatch___compat(struct task_struct *p, u64 dsq_id, u64 slice, u64 enq_flags) __ksym __weak;

static __always_inline void eqs_dsq_insert(struct task_struct *p, u64 dsq_id, u64 slice, u64 enq_flags)
{
    if (bpf_ksym_exists(scx_bpf_dsq_insert___v2))
        scx_bpf_dsq_insert___v2(p, dsq_id, slice, enq_flags);
    else if (bpf_ksym_exists(scx_bpf_dsq_insert___v1))
        scx_bpf_dsq_insert___v1(p, dsq_id, slice, enq_flags);
    else
        scx_bpf_dispatch___compat(p, dsq_id, slice, enq_flags);
}

/*
 * EQS Enqueue: give the task its current quantum and put it on the shared global DSQ.
 * With no ops.dispatch, each CPU pulls from SCX_DSQ_GLOBAL in FIFO order and
 * respects the task's affinity mask.
 */
SEC("struct_ops/eqs_enqueue")
void BPF_PROG(eqs_enqueue, struct task_struct *p, u64 enq_flags)
{
    struct eqs_task_state *state;
    u64 slice = DEFAULT_QUANTUM_NS;

    state = bpf_task_storage_get(&eqs_state_map, p, 0,
                                 BPF_LOCAL_STORAGE_GET_F_CREATE);
    if (state) {
        if (state->current_quantum_ns == 0)
            state->current_quantum_ns = DEFAULT_QUANTUM_NS;
        slice = state->current_quantum_ns;
    }

    eqs_dsq_insert(p, SCX_DSQ_GLOBAL, slice, enq_flags);
}

/*
 * EQS Stopping: adjust the quantum from how the task stopped running.
 *   slice == 0            -> used the whole quantum (CPU-bound): grow it.
 *   !runnable             -> blocked/slept before the quantum ran out
 *                            (I/O-bound or interactive): shrink it.
 *   runnable && slice > 0 -> preempted (e.g. by an RT task) or moved before its
 *                            quantum ran out. That says nothing about the task's
 *                            behaviour, so leave the quantum alone. The old code
 *                            counted preemption as "yielded early" and shrank
 *                            CPU-bound tasks when busy RT work preempted them.
 */
SEC("struct_ops/eqs_stopping")
void BPF_PROG(eqs_stopping, struct task_struct *p, bool runnable)
{
    struct eqs_task_state *state;
    u64 q;

    state = bpf_task_storage_get(&eqs_state_map, p, 0, 0);
    if (!state)
        return;

    q = state->current_quantum_ns;
    if (p->scx.slice == 0) {
        q += QUANTUM_STEP_NS;
        if (q > MAX_QUANTUM_NS)
            q = MAX_QUANTUM_NS;
    } else if (!runnable) {
        q = q > MIN_QUANTUM_NS + QUANTUM_STEP_NS ? q - QUANTUM_STEP_NS : MIN_QUANTUM_NS;
    }
    state->current_quantum_ns = q;
}

/* Record why sched_ext unloaded us (kind 0 = still running / never exited). */
SEC("struct_ops/eqs_exit")
void BPF_PROG(eqs_exit, struct scx_exit_info *ei)
{
    bpf_probe_read_kernel_str(exit_reason, sizeof(exit_reason), ei->reason);
    bpf_probe_read_kernel_str(exit_msg, sizeof(exit_msg), ei->msg);
    exit_kind = ei->kind;
}

/*
 * Telemetry: one event per context switch, for every task on the system (the GUI
 * lists all processes so you can choose which to move to EQS). Overhead is a hash
 * update plus a ringbuf reserve per switch; that is small but not zero, so turn it
 * off before measuring latency-sensitive workloads.
 */
SEC("tp_btf/sched_switch")
int BPF_PROG(handle_sched_switch, bool preempt, struct task_struct *prev, struct task_struct *next)
{
    struct sched_event *e;
    struct eqs_task_state *state;
    u32 tid = next->pid;
    u32 cpu = bpf_get_smp_processor_id();
    u32 is_migration = 0;

    if (tid == 0) /* idle task */
        return 0;

    u32 *prev_cpu = bpf_map_lookup_elem(&prev_cpu_map, &tid);
    if (prev_cpu && *prev_cpu != cpu)
        is_migration = 1;
    bpf_map_update_elem(&prev_cpu_map, &tid, &cpu, BPF_ANY);

    e = bpf_ringbuf_reserve(&rb, sizeof(*e), 0);
    if (!e)
        return 0;

    e->timestamp = bpf_ktime_get_ns();
    e->pid = next->tgid;
    e->tid = tid;
    e->cpu_id = cpu;
    e->numa_node = bpf_get_numa_node_id();
    e->is_migration = is_migration;
    e->policy = next->policy;
    e->vruntime = next->se.vruntime;
    state = bpf_task_storage_get(&eqs_state_map, next, 0, 0);
    e->quantum_ns = (state && next->policy == EQS_SCHED_EXT) ? state->current_quantum_ns : 0;
    bpf_probe_read_kernel_str(&e->comm, sizeof(e->comm), next->comm);

    bpf_ringbuf_submit(e, 0);
    return 0;
}

/* Bind hooks to the sched_ext ops struct */
SEC(".struct_ops.link")
struct sched_ext_ops eqs_ops = {
    .enqueue  = (void *)eqs_enqueue,
    .stopping = (void *)eqs_stopping,
    .exit     = (void *)eqs_exit,
    .flags    = SCX_OPS_SWITCH_PARTIAL | SCX_OPS_ENQ_LAST,
    .name     = "eqs",
};
