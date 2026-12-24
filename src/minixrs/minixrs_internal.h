/*
 * Internal declarations shared by the minix.rs port files in this directory.
 *
 * Deliberately not installed into the sysroot: nothing outside libc calls the
 * IPC trap directly. A C program reaches the servers through ordinary POSIX
 * wrappers, which is the entire point of the port.
 */

#ifndef _MINIXRS_INTERNAL_H
#define _MINIXRS_INTERNAL_H

#include <features.h>

#include <minixrs/ipc.h>

/* The IPC trap (ipc.c). Returns the kernel's reply code in x0. */
hidden long __minixrs_ipc(long endpoint, long primitive, message *m);

/*
 * The syscall dispatcher (_syscall.c). Declared here as well as in
 * arch/aarch64/syscall_arch.h so the DEFINITION sees the `hidden` attribute:
 * _syscall.c includes the public <sys/syscall.h>, not src/internal/syscall.h,
 * so without this it would be compiled with default visibility while every
 * caller expects hidden. Harmless in a static-only build, wrong the moment
 * --disable-shared is dropped, and inconsistent with __minixrs_ipc either way.
 *
 * src/thread/aarch64/syscall_cp.s branches here too, which is why it is not
 * static.
 */
hidden long __minixrs_syscall(long n, long a, long b, long c, long d, long e,
                              long f);

/*
 * Payload offsets of VM_BRK, VM_MMAP and VM_MUNMAP. Not emitted by
 * tools/gen-c-headers: on the Rust side each is documented in its callnr.rs
 * doc comment (slices 3.5, 3.6) rather than named as a constant. Spelled out
 * here so the C side states the offsets it depends on instead of burying bare
 * numbers. (The PM offsets ARE generated, into <minixrs/callnr.h>.)
 * VM_BRK's request break and its reply break share 0..8
 * (u64); VM_MMAP's request length and its reply base share 0..8 (u64);
 * VM_MUNMAP takes the base in 0..8 and the length in 8..16 (u64 each).
 */
#define VM_BRK_ADDR_OFF    0
#define VM_MMAP_LEN_OFF    0
#define VM_MMAP_ADDR_OFF   0
#define VM_MUNMAP_ADDR_OFF 0
#define VM_MUNMAP_LEN_OFF  8

#endif
