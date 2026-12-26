# Win32 IPC Extensions

## What is it?

The Windows inter-process communication surface beyond ALPC: named pipes, mailslots, I/O completion ports, named synchronisation objects, legacy LPC and an asynchronous submission ring. Anonymous pipes, a fixed-size completion port pool and the named event, mutant and semaphore objects exist today; named pipe servers, mailslots, LPC and the submission ring do not.

## How does it work?

**Anonymous pipes.** [`pipe.c`](../../src/kernel/ipc/pipe.c) keeps a pool of `PIPE_MAX` (16) pipes, each with a `PIPE_BUF_SIZE` (4096 byte) ring buffer, created by `pipe_create()` and reached from user mode through `SYS_PIPE`. `NtCreateNamedPipeFile` is registered, but it creates an anonymous pipe through the same path: there is no `\Device\NamedPipe\` namespace and no server endpoint.

**I/O completion ports.** [`nt_file.c`](../../src/kernel/nt/nt_file.c) keeps 16 ports in a static pool; each `IO_COMPLETION_PORT` is a ring of `IOCP_MAX_ENTRIES` (64) completion entries guarded by a spinlock ([`nt_file.h`](../../include/kernel/nt/nt_file.h)). `NtCreateIoCompletion`, `NtSetIoCompletion` and `NtRemoveIoCompletion` are registered, and ALPC posts message completions to a port with `io_completion_post()`. Ports are not Object Manager objects and cannot yet be associated with file handles.

**Named sync objects.** Events, mutants and semaphores are Object Manager objects with names, created through `NtCreateEvent`, `NtCreateMutant` and `NtCreateSemaphore` (see [Synchronisation Primitives](advanced-sync.md)).

**ALPC** ships as its own subsystem, documented in [ALPC and Message Ports](../kernel/alpc-message-ports.md); this roadmap owns only its extensions.

**Stubs.** `NtCreateMailslotFile` returns `STATUS_INVALID_DEVICE_REQUEST`, and all fifteen LPC services in [`nt_lpc.c`](../../src/kernel/nt/nt_lpc.c) return `STATUS_NOT_IMPLEMENTED`.

```mermaid
flowchart LR
    U[User process] -->|SYS_PIPE / NtCreateNamedPipeFile| P[anonymous pipe pool, 16 x 4 KiB]
    U -->|NtCreateIoCompletion| C[IOCP pool, 16 x 64 entries]
    A[ALPC ports] -->|io_completion_post| C
    U -->|NtRemoveIoCompletion| C
```

## What are its interfaces?

| Interface | Purpose |
| --- | --- |
| `pipe_create()`, `pipe_close()`, `SYS_PIPE` | Anonymous pipes ([`pipe.h`](../../include/kernel/ipc/pipe.h)) |
| `NtCreateNamedPipeFile` | Registered; creates an anonymous pipe ([`nt_syscall.c`](../../src/kernel/nt/nt_syscall.c)) |
| `NtCreateIoCompletion`, `NtSetIoCompletion`, `NtRemoveIoCompletion`, `io_completion_post()` | Completion ports ([`nt_file.c`](../../src/kernel/nt/nt_file.c)) |
| `AlpcAssociateCompletionPort()` | Route ALPC messages to a completion port ([`alpc_port.h`](../../include/kernel/ipc/alpc_port.h)) |
| `NtCreateMailslotFile`, LPC services | Registered stubs |

## How do I use it?

A Win32 program can create an anonymous pipe pair and a completion port today; `CreateNamedPipe` servers and mailslots fail. Pipes are tested in [`test_ipc.c`](../../src/kernel/test/test_ipc.c) and completion ports through ALPC in [`test_alpc.c`](../../src/kernel/test/test_alpc.c):

```bash
bash scripts/test.sh SUITE=ipc
bash scripts/test.sh SUITE=abi
```

## What is not implemented yet?

- **Named pipe servers, instances and overlapped I/O** (Named Pipes (NPFS), Named Pipe Instances + Overlapped I/O).
- **Mailslots** (Mailslots (MSFS)).
- **Object-backed completion ports** with file-handle association, a worker pool and a completion hook for device interrupts (I/O Completion Ports, IOCP Worker Thread Pool).
- **Waitable named sync objects** through the shared wait interface (Win32 Ob-Backed Named Sync Objects).
- **LPC and the ALPC extensions** (LPC Basic, ALPC Extensions).
- **`ImpossibleRing`**, the asynchronous submission ring (`ImpossibleRing`).
- **The remaining IPC system calls** (IPC Syscalls Wired to SSDT).
- **Anonymous pipe hardening.** Slot claims are not atomic across CPUs, and `pipe_create()` returns the same `-1` for a full pool and an allocation failure (Anonymous-Pipe Hardening).

## How does it compare with Windows 11 and Linux?

Windows 11 has named pipes, mailslots, completion ports, named sync objects, LPC and ALPC; Linux has byte-stream FIFOs, no mailslots, and `epoll` and `io_uring` in place of completion ports. FarfaOS 64 has ALPC, anonymous pipes, a small completion port pool and named sync objects, with every row of the roadmap's table still open. The planned addition beyond both is `ImpossibleRing`, a submission ring in the style of `io_uring` that works for every handle type.

## See also

- Win32 IPC Extensions and Async I/O roadmap
- [ALPC and Message Ports](../kernel/alpc-message-ports.md)
- [Synchronisation Primitives](advanced-sync.md)
- [Native API and the SSDT](../kernel/native-api-ssdt.md)
