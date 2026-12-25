# Multi-Container Runtime — OS Jackfruit

![Two containers started, listed, stopped and cleaned up](docs/run.png)

Real output from December 2026, laid out as a picture. The memory monitor needs a kernel module, so memory limits are off here.

## The story

**Why I built it.** This was my operating systems mini project, built on the course's starter code. It asks what a container really is once you take Docker away.

**What I learned**

- A container is a normal process that is shown a smaller world, using `clone()` and namespaces
- A supervisor has to collect finished processes, or they stay behind as zombies
- Socket messages let separate commands talk to one running supervisor

**With more time**

- Load the kernel module on a full Linux machine and test the memory limits, which don't work under WSL
- Give containers their own network

**Where it stands.** Finished. I built and ran it again in December 2026, without admin rights, using `unshare`.

## 1. Team Information

| Name          | SRN           |
| ------------- | ------------- |
| Aarti Panchal | PES2UG24AM005 |

---

## 2. Execution Environment

**Platform Used:** WSL (Windows Subsystem for Linux)

### ⚠️ Important Note

This project was executed in a WSL environment instead of a full Ubuntu VM.

Due to WSL limitations:

* Kernel modules (`monitor.ko`) cannot be loaded
* Alpine rootfs binaries fail due to libc mismatch (glibc vs musl)

However, the following were successfully demonstrated:

* Container creation using `clone()`
* Supervisor-based lifecycle management
* Process spawning and reaping
* IPC via UNIX domain sockets
* Logging system

---

## 3. Build Instructions

```bash
sudo apt update
sudo apt install -y build-essential
make
```

---

## 4. Root Filesystem Setup

```bash
mkdir rootfs-base
wget https://dl-cdn.alpinelinux.org/alpine/v3.20/releases/x86_64/alpine-minirootfs-3.20.3-x86_64.tar.gz
tar -xzf alpine-minirootfs-3.20.3-x86_64.tar.gz -C rootfs-base

cp -a rootfs-base rootfs-alpha
cp -a rootfs-base rootfs-beta
```

---

## 5. Running the System

### Terminal 1 — Start Supervisor

```bash
sudo ./engine supervisor rootfs-base
```

### Terminal 2 — Start Containers

```bash
sudo ./engine start alpha rootfs-alpha ./cpu_hog
sudo ./engine start beta rootfs-beta ./memory_hog
```

### View Containers

```bash
sudo ./engine ps
```

### Stop Containers

```bash
sudo ./engine stop alpha
sudo ./engine stop beta
```

---

## 6. Observed Behavior

* Containers start successfully with unique PIDs
* Supervisor tracks lifecycle events
* Containers terminate automatically after execution
* Supervisor reaps child processes (no zombies)

Example output:

```
started container 'alpha' pid=952
reaped container 'alpha'
```

---

## 7. Screenshots

| # | Description                  |
| - | ---------------------------- |
| 1 | Supervisor running           |
| 2 | Container start              |
| 3 | Container lifecycle (reaped) |
| 4 | Multiple containers          |
| 5 | engine ps output             |
| 6 | Stop container               |

---

## 8. Key Concepts Demonstrated

### Process Isolation

* Achieved using `clone()` with PID and mount namespaces
* Each container has isolated process view

### Supervisor Design

* Prevents zombie processes
* Tracks container metadata
* Handles lifecycle via `waitpid()`

### IPC

* UNIX domain socket for CLI communication
* Pipes for logging

---

## 9. Limitations

* Kernel module not demonstrated (WSL limitation)
* Workload binaries could not execute inside Alpine rootfs
* Memory enforcement not tested

---

## 10. Conclusion

The project successfully demonstrates a simplified container runtime:

* Container creation using namespaces
* Supervisor-based architecture
* Process lifecycle handling
* IPC and logging mechanisms

Despite environment constraints, the core runtime behavior was validated.
