#ifndef __EQS_TYPES_H
#define __EQS_TYPES_H

#define MAX_COMM_LEN 16
#define EQS_EXIT_STR_LEN 256

/* SCHED_EXT from <linux/sched.h>; vmlinux.h carries no #defines, so we name it here. */
#define EQS_SCHED_EXT 7

/* Event type emitted from BPF to User Space (one per context switch). */
struct sched_event {
    unsigned long long timestamp;
    unsigned int pid;          /* tgid (process id), what the GUI keys on */
    unsigned int tid;          /* thread id */
    unsigned int cpu_id;
    unsigned int numa_node;
    unsigned int is_migration; /* this thread last ran on a different CPU */
    unsigned int policy;       /* 0 = SCHED_NORMAL ... 7 = SCHED_EXT */
    unsigned long long vruntime;   /* CFS/EEVDF only; stale for SCHED_EXT tasks */
    unsigned long long quantum_ns; /* EQS quantum, 0 if the task is not managed by EQS */
    char comm[MAX_COMM_LEN];
};

#endif /* __EQS_TYPES_H */
