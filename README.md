# QuantumShift (EQS)

This project is a hybrid C++ eBPF and Python application that introduces the **Elastic Quantum Scheduler (EQS)** into the Linux Kernel via the `sched_ext` (SCX) framework. 

It provides both a real-time kernel-level scheduling agent and a Python-based Tkinter GUI for advanced telemetry, monitoring, algorithm simulation, and dynamic process control.

## Architecture

* **Backend (`cpp_engine/`)**: A high-performance C++ eBPF daemon. It hooks into the Linux `sched_ext` framework to implement EQS directly in the kernel. It tracks context switches, process migrations, and memory usage with low overhead using an eBPF ring buffer (one event per context switch), and dynamically adapts process quantums based on CPU/IO behavior.
* **Frontend (`python_engine/`)**: A Tkinter-based Python GUI that visualizes real-time metrics (Gantt charts, multi-core utilization, fairness metrics) and allows you to explicitly switch standard CFS processes into the custom EQS policy on the fly using `pkexec`.

## Requirements

* **OS:** Linux (Kernel 6.12+ with `CONFIG_SCHED_CLASS_EXT=y` enabled)
* **Dependencies (Backend):** `clang`, `g++`, `bpftool` (e.g. `linux-tools-$(uname -r)`), `libelf-dev`, `zlib1g-dev`, `make`. libbpf is built from the pinned `cpp_engine/libbpf` submodule.
* **Dependencies (Frontend):** Python 3.10+, `psutil`, `matplotlib`

## Build Instructions

1. **Build the Backend:**
   ```bash
   git submodule update --init      # fetches libbpf
   cd cpp_engine
   make
   ```
   `make` dumps `vmlinux.h` from the running kernel, so build on the machine (and kernel) you will run on.
2. **Install Python Dependencies:**
   ```bash
   pip install psutil matplotlib
   ```

## Running the Application

To start the platform, run the Python UI. The UI will automatically attempt to launch the C++ backend daemon using `pkexec` (it will prompt for your root password).

```bash
cd python_engine
python3 main.py
```

## Features

* **Targeted Optimization**: Using the `SCX_OPS_SWITCH_PARTIAL` flag, EQS acts as a safe, targeted performance tuner. It only manages processes that you explicitly assign to it via the UI, leaving the rest of your OS safely on the default CFS scheduler.
* **Algorithm Simulator**: Includes a fully-featured visual simulator comparing standard algorithms (FCFS, SJF, RR, MLQ) against the custom EQS logic.

## How EQS works

EQS gives each task its own timeslice (quantum) and adjusts it as the task runs:

| How the task stopped running | What EQS concludes | Quantum change |
| --- | --- | --- |
| Used its whole slice | CPU-bound | +2 ms (max 20 ms) |
| Blocked/slept before the slice ended | I/O-bound or interactive | -2 ms (min 2 ms) |
| Preempted while still runnable | Nothing (not the task's choice) | unchanged |

New tasks start at 4 ms. Every EQS task goes into one shared global FIFO queue.

## Expected effects (hypotheses, not yet measured)

1. **Fewer involuntary context switches for CPU-bound work.** Longer slices mean fewer preemptions, which should help throughput (makespan) for work like compiling or rendering.
2. **Shorter slices for interactive tasks.** A task that keeps sleeping early is held to short slices. This adapts rather than enforces a hard cap: if it becomes CPU-bound it grows back to 20 ms in about 9 slices.
3. **Trade-off.** Long slices hurt latency for anything waiting behind a CPU-bound task on the same CPU. EQS is designed for throughput, not tail latency.

The simulator tab compares the policies on mock workloads only. Real-kernel numbers (involuntary switches from `/proc/<pid>/status`, makespan, wakeup latency via `perf sched` or `runqlat`) still need to be measured against CFS/EEVDF.

## Verifying it runs

```bash
sudo ./cpp_engine/sched_daemon        # prints JSON telemetry once a second
cat /sys/kernel/sched_ext/state       # "enabled" while the daemon is running
cat /sys/kernel/sched_ext/root/ops    # "eqs"
# then move a process to EQS with the GUI's "Policy" button (sched_setscheduler(pid, 7, ...))
```

If sched_ext unloads the scheduler (a bad DSQ id, a watchdog stall), the daemon prints the kernel's exit reason to stderr and exits with code 2.
