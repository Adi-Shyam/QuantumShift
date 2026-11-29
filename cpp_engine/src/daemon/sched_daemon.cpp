#include <iostream>
#include <map>
#include <string>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <unistd.h>
#include <bpf/libbpf.h>
#include "eqs.skel.h"
#include "eqs_types.h"

static volatile sig_atomic_t exiting = 0;

static void sig_handler(int) {
    exiting = 1;
}

struct TaskInfo {
    std::string comm;
    unsigned int cpu = 0;
    unsigned int numa = 0;
    unsigned int policy = 0;
    unsigned long long vruntime = 0;
    unsigned long long quantum_ns = 0;
    unsigned int migrations = 0;
    unsigned long mem_kb = 0;
};

static unsigned long get_mem_kb(int pid) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/statm", pid);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    unsigned long size, resident;
    int n = fscanf(f, "%lu %lu", &size, &resident);
    fclose(f);
    if (n != 2) return 0;
    return resident * (sysconf(_SC_PAGESIZE) / 1024);
}

/* comm is chosen by the process (prctl/exec name), so escape it before putting it in JSON. */
static std::string json_escape(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { out += '\\'; out += c; }
        else if (c < 0x20) { char buf[8]; snprintf(buf, sizeof(buf), "\\u%04x", c); out += buf; }
        else out += c;
    }
    return out;
}

static std::map<unsigned int, TaskInfo> task_stats;

static int handle_event(void *, void *data, size_t) {
    const auto *e = static_cast<const struct sched_event *>(data);

    auto &info = task_stats[e->pid];
    info.comm = std::string(e->comm, strnlen(e->comm, MAX_COMM_LEN));
    info.cpu = e->cpu_id;
    info.numa = e->numa_node;
    info.policy = e->policy;
    info.vruntime = e->vruntime;
    info.quantum_ns = e->quantum_ns;
    if (e->is_migration)
        info.migrations++;
    return 0;
}

static void render_json() {
    std::cout << "[";
    bool first = true;
    for (auto it = task_stats.rbegin(); it != task_stats.rend(); ++it) {
        if (it->second.comm.empty()) continue;

        it->second.mem_kb = get_mem_kb(it->first);

        if (!first) std::cout << ",";
        first = false;

        std::cout << "{"
                  << "\"pid\":" << it->first << ","
                  << "\"comm\":\"" << json_escape(it->second.comm) << "\","
                  << "\"cpu\":" << it->second.cpu << ","
                  << "\"numa\":" << it->second.numa << ","
                  << "\"policy\":" << it->second.policy << ","
                  << "\"vruntime\":" << it->second.vruntime << ","
                  << "\"quantum_ns\":" << it->second.quantum_ns << ","
                  << "\"migrations\":" << it->second.migrations << ","
                  << "\"mem_kb\":" << it->second.mem_kb
                  << "}";
    }
    std::cout << "]\n";
    std::cout.flush();
}

/* Print why sched_ext unloaded EQS, if it did. Returns true if it exited. */
static bool report_scx_exit(const struct eqs_bpf *skel) {
    if (skel->bss->exit_kind == 0)
        return false;
    std::cerr << "{\"error\": \"EQS scheduler was unloaded by sched_ext\", \"kind\": "
              << skel->bss->exit_kind << ", \"reason\": \"" << json_escape(skel->bss->exit_reason)
              << "\", \"msg\": \"" << json_escape(skel->bss->exit_msg) << "\"}\n";
    return true;
}

int main() {
    struct eqs_bpf *skel = nullptr;
    struct ring_buffer *rb = nullptr;
    struct bpf_link *ops_link = nullptr;
    int err;

    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);

    skel = eqs_bpf__open();
    if (!skel) {
        std::cerr << "{\"error\": \"Failed to open BPF skeleton\"}\n";
        return 1;
    }

    /*
     * New libbpf (1.5+) auto-attaches .struct_ops.link maps inside
     * eqs_bpf__attach(). We attach the scheduler ourselves below so we hold
     * the link and can report errors separately, so turn auto-attach off;
     * otherwise the second registration fails with EEXIST/EBUSY.
     */
    bpf_map__set_autoattach(skel->maps.eqs_ops, false);

    err = eqs_bpf__load(skel);
    if (err) {
        std::cerr << "{\"error\": \"Failed to load BPF skeleton (is the kernel 6.12+ with CONFIG_SCHED_CLASS_EXT=y?)\"}\n";
        eqs_bpf__destroy(skel);
        return 1;
    }

    err = eqs_bpf__attach(skel); /* attaches the sched_switch telemetry tracepoint */
    if (err) {
        std::cerr << "{\"error\": \"Failed to attach BPF skeleton\"}\n";
        eqs_bpf__destroy(skel);
        return 1;
    }

    ops_link = bpf_map__attach_struct_ops(skel->maps.eqs_ops);
    if (!ops_link) {
        std::cerr << "{\"error\": \"Failed to attach sched_ext ops (another sched_ext scheduler may already be running)\"}\n";
        eqs_bpf__destroy(skel);
        return 1;
    }

    rb = ring_buffer__new(bpf_map__fd(skel->maps.rb), handle_event, nullptr, nullptr);
    if (!rb) {
        std::cerr << "{\"error\": \"Failed to create ring buffer\"}\n";
        bpf_link__destroy(ops_link);
        eqs_bpf__destroy(skel);
        return 1;
    }

    auto last_render = std::chrono::steady_clock::now();
    auto last_clear = last_render;
    int ret = 0;

    while (!exiting) {
        err = ring_buffer__poll(rb, 100 /* timeout, ms */);
        if (err == -EINTR)
            break;

        if (report_scx_exit(skel)) {
            ret = 2;
            break;
        }

        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_render).count() > 1000) {
            render_json();
            last_render = now;
        }

        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_clear).count() > 5000) {
            if (task_stats.size() > 500) /* keep the map bounded; dead PIDs drop out */
                task_stats.clear();
            last_clear = now;
        }
    }

    ring_buffer__free(rb);
    bpf_link__destroy(ops_link);
    eqs_bpf__destroy(skel);
    return ret;
}
