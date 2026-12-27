# musl-minixrs — the minix.rs libc fork

This is [musl libc](https://musl.libc.org/) with its Linux syscall ABI replaced
by [minix.rs](https://github.com/minixrs/minixrs) IPC. It exists so that
ordinary C programs — compiled with an unmodified clang, linked against an
almost-unmodified musl — run on a MINIX-style microkernel where every OS
service is a user-space server reached by message passing.

musl is MIT licensed; see `COPYRIGHT`. This fork adds nothing under a different
licence.

## Branch layout

| Branch | What it is |
|---|---|
| `main` | A **pristine mirror** of upstream `master`. Never commit to it. |
| `minixrs` | The port. Based on tag **`v1.2.6`** (2026-03-20). The default branch. |

`main` exists so the fork is diffable against upstream without a second remote.
Refresh it with:

```sh
git fetch upstream
git checkout main
git merge --ff-only upstream/master
```

The port branch is pinned to a **tag**, never to `main`'s head — a libc that
moves under you is not a base you can debug a kernel against. Moving to a new
release is a deliberate act:

```sh
git rebase --onto v1.2.7 v1.2.6 minixrs
git push --force-with-lease origin minixrs
```

Because the port branch is force-pushed, **the minix.rs submodule pin must be
bumped in the same PR as any rebase** (`external/musl` in the minixrs repo). A
rebase orphans the previously pinned SHA, and a submodule pointing at an
orphaned commit fails to clone rather than failing loudly at build time.

## Delta contract

The port is deliberately tiny, and staying tiny is a design goal rather than an
accident — every file that stays byte-identical to upstream is a file that
rebases for free onto the next release. **The entire minix.rs footprint is:**

| Path | What it does |
|---|---|
| `arch/aarch64/syscall_arch.h` | `__syscall0..6` call `__minixrs_syscall`; VDSO macros deleted |
| `src/thread/aarch64/syscall_cp.s` | `__syscall_cp_asm` forwards to the port instead of `svc` |
| `src/minixrs/ipc.c` | The `svc #0` IPC trap |
| `src/minixrs/_syscall.c` | Linux syscall number → server IPC |
| `src/minixrs/minixrs_internal.h` | Shared declarations for the two above |
| `crt/crt1.c` | The 28-byte `.note.minixrs.ident` ELF brand |
| `src/process/aarch64/vfork.s` | **Deleted**, so the generic `src/process/vfork.c` builds instead |
| `MINIXRS.md` | This file |
| `.entire/settings.json`, `.entire/.gitignore` | Development tooling, not the port: the [Entire](https://entire.io) session-log config. Checkpoints go to a private repository, never to this one |
| `.claude/settings.json` | Development tooling, not the port: the Claude Code hooks Entire installs |

Nothing else. `git diff v1.2.6 --stat` should show exactly three modified files
and one deleted file outside `src/minixrs/`, this file and the three tooling
files. Those three are not sources: no musl build rule reads them, so they
change nothing in `libc.a` or the crt objects, and upstream has no file at
either path for a rebase to collide with.

### Why `vfork.s` is deleted

Upstream's aarch64 `vfork` is assembly that loads `SYS_clone` into `x8` and
executes `svc 0` itself — past `syscall_arch.h`, past the port, straight onto a
trap the minix.rs kernel reads as an IPC. musl's build prefers an arch file over
the generic one of the same name, so deleting it is the whole fix: the generic
`src/process/vfork.c` is `syscall(SYS_clone, SIGCHLD, 0)`, which is exactly the
call the port maps onto `PM_FORK`. `vfork` is therefore a `fork` — the parent
is not suspended and nothing is shared — which POSIX permits.

### Why `syscall_cp.s` is in the delta

It is not enough to redirect `syscall_arch.h`. Cancellable syscalls — `read`,
`write`, `open`, `close`, … — go through `__syscall_cp`, and **which
implementation that resolves to is decided by linkage**:

- `src/thread/__syscall_cp.c` supplies a **weak** `__syscall_cp_c` that calls
  `__syscall`, and therefore the port.
- `src/thread/pthread_cancel.c` supplies a **strong** one that calls
  `__syscall_cp_asm`, which upstream ends with a bare `svc 0`.

A program that never touches `pthread_cancel` gets the safe path by accident. A
program that does silently routes every cancellable syscall onto a raw Linux
trap — which on minix.rs means the kernel reads x0/x1/x2 as an endpoint, a
primitive, and a message pointer. So `__syscall_cp_asm` forwards to
`__minixrs_syscall` instead, and the behaviour no longer depends on what else
got linked.

Cancellation itself is a no-op (no threads yet); the `__cp_begin`/`__cp_end`/
`__cp_cancel` labels are preserved so the file's shape survives until a slice
adds threads.

### Linux traps that deliberately remain

Three assembly files still contain a raw Linux `svc`. Porting them would mean
inventing a threading and signal-delivery model minix.rs does not have yet, so
they are recorded rather than rewritten. **One of them is executed today.**
Being linked into a program and being executed are different things, and the
table keeps them apart:

| File | Symbols | Linked when the program references | Is the `svc` executed today? |
|---|---|---|---|
| `src/thread/aarch64/clone.s` | `__clone` | `clone`, `pthread_create` (and `thrd_create`, `timer_create`, `mq_notify`, `aio_*`, `lio_listio`, which call it), `posix_spawn`, `posix_spawnp`, `system`, `popen`, `faccessat`, `euidaccess` | **Yes**, by `clone()` and `pthread_create`, which call `__clone` with nothing in front of it. Not by `posix_spawn` or `faccessat`: see below |
| `src/signal/aarch64/restore.s` | `__restore`, `__restore_rt` | `sigaction` and whatever is built on it: `signal`, `sigset`, `sigignore`, `siginterrupt`, `system`, `posix_spawn`, `timer_create`, `pthread_cancel`, the `set*id` family | No. `sigaction` only takes the symbol's address; `rt_sigaction` answers `-ENOSYS`, and the kernel delivers no handler, so nothing ever returns through a restorer |
| `src/thread/aarch64/__unmapself.s` | `__unmapself` | `pthread_create` | No. It runs when a detached thread exits, and no thread ever starts |

There was a fourth, `src/process/aarch64/vfork.s`. Any program calling `vfork`
executed it, and it is deleted rather than recorded (see the delta contract
above).

#### What happens when `clone.s` traps

`clone()` (`src/linux/clone.c`) and `pthread_create`
(`src/thread/pthread_create.c`) reach `__clone`'s first `svc` in an ordinary
single-threaded program. The kernel has one trap and reads it as an IPC call:
`x0` is an endpoint, the low 32 bits of `x1` the primitive, `x2` the message
pointer. At that `svc`, `clone.s` has put the clone flags in `x0` and the child
stack, **aligned down to 16 bytes**, in `x1`. A multiple of 16 is never one of
`SEND` / `RECEIVE` / `SENDREC` / `NOTIFY` / `SENDNB` (1–5), so the kernel's
dispatcher answers `EBADCALL` without blocking and without reading a message.
(If the low 32 bits are exactly 16 that is `SENDA`, which no user process's
trap mask permits: `ETRAPDENIED` instead.)

Kernel errnos are **negative on the wire** — `EBADCALL` is `-209`,
`ETRAPDENIED` `-211` — and that is what comes back in `x0`. So both callers
fail, and neither mistakes the answer for a pid or a thread:

- `pthread_create` treats any negative result as failure: it unlinks the
  half-built thread, unmaps its stack and returns `EAGAIN`. One thing is not
  undone — the one-time "this process is threaded" setup it performs before
  trying (`libc.threaded`), so stdio takes its stream locks from then on, with
  nobody to contend for them.
- `clone()` passes the result through `__syscall_ret`, whose window
  `[-4095, -1]` it falls in: `-1`, with `errno` **209**. That is `EBADCALL`, a
  minix.rs IPC errno no POSIX program knows; `strerror` calls it "No error
  information".

This is failing closed by the kernel's refusal of a malformed IPC call, not by
anything the port decided. **Known and still open, not fixed here:** both should
be refused inside libc — `ENOSYS` from `clone()`, `EAGAIN` from
`pthread_create` without trapping at all — or `clone.s` ported. Until then the
safety of this path rests on stack alignment and on the kernel's dispatcher,
and a change to either must re-read this section.

#### What keeps `posix_spawn` and `faccessat` off it

`posix_spawn` calls `__clone` with `CLONE_VM | CLONE_VFORK`, and the only thing
in its way today is the `pipe2` it issues first: that answers `-ENOSYS` and
`posix_spawn` returns the error before it gets there. **The day `pipe2` gets a
mapping, `clone.s` must be ported or `posix_spawn` must be routed around it in
the same change** — `system` and `popen` are built on `posix_spawn`, so they
follow it. (`popen` fails even earlier, on its own `pipe2`.) That change also
has a stack to size: `posix_spawn` runs its child on a `1024 + PATH_MAX` byte
(5120) local array, and the port's `execve` puts a `PM_EXEC_ARGS_MAX` (4096)
byte block on whatever stack it is called on.

`faccessat` reaches `__clone` only with `AT_EACCESS` and a real uid that differs
from the effective one. `getuid` and `geteuid` both answer `-ENOSYS` — the same
bits — so they compare equal and it takes the plain-syscall path; `pipe2` would
stop it next in any case.

#### Auditing a binary

```sh
llvm-objdump -d <binary> | awk '/^[0-9a-f]+ </{fn=$2} /\tsvc\t/{print fn, $0}'
```

A program shows exactly **one** hit, in `__minixrs_ipc`, as long as it
references nothing in the table's third column — which a program that sticks to
stdio, files, `malloc`, `fork`, `vfork`, `execve`, `wait`, `kill`, `raise` and
`abort` does not (`abort` issues `rt_sigaction` by number and never takes a
restorer's address). Hits in `__clone`, `__restore_rt` or `__unmapself` mean
one of those functions was linked, not that its `svc` runs: `system("true")`
pulls in both `clone.s` and `restore.s` and executes neither. Only the
`__clone` hit can execute, and only through the two callers above. These link
sets are read off the archive members' undefined symbols, not off a
disassembled program.

**No Makefile change is needed** to build `src/minixrs/`: musl globs its source
directories (`SRC_DIRS = $(addprefix $(srcdir)/,src/* …)` in the `Makefile`), so
a new `src/<name>/` directory is picked up automatically. Verified against the
v1.2.6 tree.

`src/internal/syscall_ret.c` is **untouched on purpose**. It treats a return
value in `[-4095, -1]` as an errno, and minix.rs errno magnitudes are `1..=40`
and `>= 200` (phase-5 decision D7), so all of them land inside that window. The
POSIX block additionally uses the same values Linux and musl do, which is why
musl's stock `bits/errno.h` needs no edit either.

## The seam

musl's ~297 `__syscall` call sites are all unmodified. They still emit Linux
syscall numbers. `arch/aarch64/syscall_arch.h` is the one place that knows
better: instead of executing `svc` with the number in `x8`, every `__syscallN`
calls `__minixrs_syscall`, which switches on the Linux number and issues the
corresponding server round-trip.

Keeping that shape — rather than rewriting call sites — is what lets the other
~1900 source files stay identical to upstream.

The IPC trap ABI is fixed by the kernel's `trap.S` and reproduced exactly in
`src/minixrs/ipc.c`. It is the C twin of the Rust `minixrs-ipc` crate:

```
x0 = endpoint (also receives the result)
x1 = IPC primitive (SEND / RECEIVE / SENDREC / NOTIFY / SENDNB)
x2 = pointer to the 104-byte message
svc #0
```

### Implemented syscalls

| Linux syscall | minix.rs mapping |
|---|---|
| `writev` | one `VFS_WRITE` per iovec, counts summed; partial progress reported on a mid-loop error |
| `write` | one `VFS_WRITE` |
| `readv` | one `VFS_READ` per iovec, counts summed; stops at the first short read |
| `read` | one `VFS_READ` |
| `openat` | `VFS_OPEN`; `dirfd` and `mode` ignored, `O_LARGEFILE` stripped; `O_CLOEXEC` honoured |
| `close` | `VFS_CLOSE` |
| `lseek` | `VFS_LSEEK`; the position comes back in the payload |
| `dup` | `VFS_FCNTL` with `F_DUPFD` and argument 0 — the message `fcntl(fd, F_DUPFD, 0)` sends |
| `dup3` | `VFS_DUP`, all three arguments passed through unchecked; `dup2` of two different descriptors arrives here as `dup3` with flags 0 (`dup2(fd, fd)` is an `F_GETFD` instead) |
| `fcntl` | `VFS_FCNTL`, `cmd` and `arg` passed through; VFS answers `EBADF` for a descriptor that is not open, then `EINVAL` for a command it does not serve |
| `brk` | `VM_BRK`, with Linux semantics: always a break, never an errno |
| `mmap` | `VM_MMAP`, for `MAP_PRIVATE\|MAP_ANONYMOUS` without `MAP_FIXED` only; `prot` ignored; anything else `-ENOSYS` |
| `munmap` | `VM_MUNMAP`, whole mappings only |
| `exit_group`, `exit` | `PM_EXIT` (does not return) |
| `getpid` | `PM_GETPID`; the pid is the reply's `m_type` |
| `getppid` | the same `PM_GETPID`; the parent's pid is in the reply payload |
| `clone` | `PM_FORK`, only for `flags == SIGCHLD` and no stack (what `fork` and `vfork` pass); anything else `-ENOSYS` |
| `execve` | `PM_EXEC` with the argument block built on the stack; a path not starting with `/` is `-ENOENT`; does not return on success |
| `wait4` | `PM_WAIT`; when a child is reaped the status is stored and a non-NULL `rusage` is zero-filled |
| `kill` | `PM_KILL` |
| `tkill` | `PM_GETPID` then `PM_KILL`, for the caller's own tid (`1`); any other tid `-ESRCH` |
| `set_tid_address` | constant tid `1` |
| `ioctl` | `-ENOTTY` |
| everything else | `-ENOSYS` |

That is twenty-four syscalls. Two of the `-ENOSYS` answers are deliberate rather
than merely pending: `rt_sigprocmask` (and `rt_sigaction`), which `_Fork`,
`fork`, `raise` and `abort` call and whose result they ignore — there are no
handlers, so there is no mask to keep — and `pipe2`, which is what stops
`posix_spawn` short of `__clone` (see "Linux traps that deliberately remain").
Mapping `dup`, `dup3` and `fcntl` did not move that: `posix_spawn` and `system`
still stop at `pipe2`, and `__clone`'s raw trap is still right behind it.

It did move one other caller. `aio_read`, `aio_write` and `aio_fsync` (and
`lio_listio` through them) probe their descriptor with `fcntl(fd, F_GETFD)`
before starting a worker thread. While `fcntl` answered `-ENOSYS` they stopped
there; now that `F_GETFD` is served, on an open descriptor they go on to
`pthread_create` and so to `__clone`'s `svc`. The outcome is the one described
under "What happens when `clone.s` traps": `EAGAIN`, and `libc.threaded` left
set. **Known and still open**, with the rest of that section.

The port keeps no list of `fcntl` commands and checks nothing before a `dup3`:
VFS owns the errnos and their precedence. `VFS_FCNTL` looks the descriptor up
first, so one that is not open is `EBADF` whatever the command. It serves
`F_DUPFD`, `F_DUPFD_CLOEXEC`, `F_GETFD`, `F_SETFD` and `F_GETFL`; on an open
descriptor every other command, `F_SETFL` and the file locks included, is
`EINVAL`, which is what musl's `F_DUPFD_CLOEXEC` and `F_GETOWN` fallbacks expect
of an old kernel. `VFS_DUP` always names its target:
one outside the descriptor row, any negative number included, is `EBADF`, and
one equal to the source is `EINVAL`. `_syscall.c` pins `O_CLOEXEC`,
`FD_CLOEXEC` and the five served commands against `<fcntl.h>` with
`_Static_assert`s, since they travel untranslated.

`execve` refuses a relative path itself because PM would not: PM reads a name
without a leading `/` as a **boot-module name**, so `execve("worker", …)` passed
through would replace the caller with the boot module `worker`. There is no
working directory for a relative path to mean anything else.

`ioctl` returning `-ENOTTY` is load-bearing rather than merely harmless:
`__stdout_write` sets `f->lbf = -1` when `TIOCGWINSZ` fails, which makes stdout
**fully buffered**. `printf` output is then flushed by `exit()`'s
`__stdio_exit`, so the flush path is exercised by any program that prints.

`writev` is the one that carries stdio — `__stdio_write` always calls `writev`,
never `write`, and loops until the returned count equals what it asked for. The
count returned must therefore be exact; over-reporting makes musl believe a
flush completed that did not.

## Linux dependency inventory (re-derived against v1.2.6)

musl references **341 distinct `SYS_*` numbers** across 297 call sites. The port
implements twenty-four (the table above). That is viable only because of what the
startup path does *not* do — each of the following was re-read in the v1.2.6 source, not assumed:

| Fact | Consequence |
|---|---|
| `__init_libc` returns early when `AT_UID==AT_EUID && AT_GID==AT_EGID && !AT_SECURE` — all read `0` when absent from the auxv | the secure-mode branch, the **only** `ppoll`/`open` in startup, never runs |
| `__init_ssp(NULL)` (no `AT_RANDOM`) derives the canary as `&__stack_chk_guard * 1103515245` | no syscall |
| `__init_tp` issues exactly one syscall, `set_tid_address` | `__set_thread_area` is `msr tpidr_el0` inline asm on aarch64 (v1.2.6 replaced the `.s` file) |
| `__init_tls` uses the static `builtin_tls` when the program has no `PT_TLS` | no `mmap` |
| `__init_tls` walks `AT_PHDR` / `AT_PHNUM` / `AT_PHENT` | the kernel must supply them — minix.rs does, since slice 5.5 |
| `__set_thread_area` walks `libc.auxv` to mask SME hwcap bits | the auxv **must** be `AT_NULL`-terminated |

Tiers of what remains, roughly by distance:

- **Done:** file I/O (`openat`, `read`, `readv`, `close`, `lseek`),
  descriptors (`dup`, `dup2` through `dup3`, `fcntl` for the commands above),
  memory (`brk`, `mmap`, `munmap`) and processes (`getpid`, `getppid`, `clone` as
  fork, `execve`, `wait4`, `kill`, `tkill`).
- **Needs a server request first:** `pipe2` (and with it `posix_spawn`,
  `system` and `popen` — but see the `__clone` warning under "Linux traps that
  deliberately remain"), `fstat` and the rest of the metadata calls, a working
  directory (`chdir`, `getcwd`, relative paths). These are referenced by code
  that links today; they simply answer `-ENOSYS`. `F_SETFL` and the file locks
  belong here too, but as `fcntl` commands they answer `EINVAL` (see above).
- **Needs kernel work:** `mprotect` and file-backed or fixed `mmap`, `futex`
  and thread-creating `clone` (no threads yet), signal delivery
  (`rt_sigaction`, `rt_sigprocmask` and friends — minix.rs signals take their
  default disposition and nothing can install a handler).
- **Wholly Linux, unlikely to ever be ported:** everything under `src/linux/`
  (`epoll`, `inotify`, `sendfile`, `prctl`, cgroup and namespace calls), plus
  `src/aio`, `src/mq`, and the netlink paths in `src/network`. These compile
  into `libc.a` and fail if called; nothing links them in by accident. Almost
  all of them fail with `-ENOSYS` from the port's `default:` arm. The
  exceptions are the ones that do not go through the port at all: `clone()`
  (`src/linux/clone.c`) calls `__clone` and fails with `errno` 209, and
  `src/aio`, on an open descriptor, starts its worker with `pthread_create`,
  which fails with `EAGAIN`
  — see "Linux traps that deliberately remain".

## The ELF brand

Every minix.rs user-space binary carries a 28-byte `.note.minixrs.ident` note
(the normative spec is `docs/abi-note.md` in the minixrs tooling repo). The
kernel **refuses to load an unbranded ELF**.

The note is emitted from `crt/crt1.c` as a `.pushsection` global asm, so every C
binary gets it regardless of how it was linked, and no program has to opt in.
`crt1.o` is linked explicitly into every executable rather than pulled from an
archive, so — unlike a `libc.a` member — it can never be dropped by
archive-member selection.

Its bytes are identical to what the Rust `minixrs_abi_note::brand!()` macro
emits, so a C binary and a Rust one are indistinguishable to the verifier:

```
08 00 00 00              namesz = 8
08 00 00 00              descsz = 8
01 00 00 00              type   = NT_MINIXRS_IDENT
6d 69 6e 69 78 72 73 00  "minixrs\0"
01 00 00 00              abi_version = 1
00 00 00 00              flags = 0
```

A linker script consuming this libc must `KEEP()` the section and give it a
dedicated `PT_NOTE` at the start of the read-only `PT_LOAD`. Regressing the
brand fails the **minix.rs kernel build**, not the boot: `kernel/build.rs` runs
the same `scan_brand` check when it packs the boot archive.

## Building

The canonical build is `tools/build-musl.sh` in the minixrs repo, which drives
configure/make into a cached sysroot at `target/musl-sysroot`. To build by hand:

```sh
mkdir build && cd build
SR="$(rustc --print sysroot)"; AR=$(echo "$SR"/lib/rustlib/*/bin/llvm-ar)
../configure --target=aarch64-linux-musl --disable-shared \
  --prefix=/path/to/sysroot \
  CC="clang --target=aarch64-unknown-linux-musl" \
  AR="$AR" RANLIB="$AR s" \
  CFLAGS="-I/path/to/minixrs/target/gen-c-headers/include"
make && make install
```

Notes:

- Build **out of tree**. The minixrs repo vendors this as a submodule and its
  CI asserts a clean `git status`, so nothing may be written into the work tree.
- `RANLIB="$AR s"` rather than `llvm-ranlib`: the pinned Rust toolchain ships
  `llvm-ar` but **not** `llvm-ranlib`. `llvm-ar s` writes the archive index,
  which is all `ranlib` is for here.
- The `CFLAGS` `-I` is how `src/minixrs/*.c` finds `<minixrs/ipc.h>` under
  musl's `-nostdinc`. Those headers are generated by `cargo gen-c-headers` in
  the minixrs repo from the live Rust constants — they are a build artifact and
  are never committed to either repo.
- configure's linker probes all fail under Apple clang (its default linker is
  ld64). That is harmless: `--disable-shared` means only `libc.a` and the crt
  objects are produced, and consumers link with `rust-lld`.
