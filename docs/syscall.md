# `sys_call` — raw kernel access from Sable

`sys_call` is a builtin that drops you onto the operating system's syscall surface
with no runtime in between. It is the one primitive that makes OS-level tools
(hidraw, EC registers, sockets, ioctls, mmap) writable as **pure Sable libraries**
instead of compiler patches.

```
sys_call(nr, a1, a2, a3, a4, a5, a6) -> int
```

Always pass all seven arguments; use `0` for unused ones. On failure the result
is negative (`-errno` on Linux, `-1` on Windows).

The meaning of `nr` depends on the output target.

## Linux (`--elf`): real syscall numbers

`nr` is the literal x86-64 syscall number and the six args go straight into
`rdi rsi rdx r10 r8 r9`. There is no abstraction layer: anything `man 2` lists
works. The result is the kernel's `rax`, so errors arrive as `-errno`.

```c
fn sys_write(fd: int, buf: ptr, len: int) -> int => sys_call(1, fd, buf, len, 0, 0, 0)
fn sys_read(fd: int, buf: ptr, len: int) -> int => sys_call(0, fd, buf, len, 0, 0, 0)
fn sys_openat(path: str, flags: int) -> int   => sys_call(257, -100, path, flags, 0, 0, 0)
fn sys_close(fd: int) -> int                  => sys_call(3, fd, 0, 0, 0, 0, 0)
fn sys_ioctl(fd: int, req: int, arg: ptr) -> int => sys_call(16, fd, req, arg, 0, 0, 0)
fn sys_mmap(a: int, l: int, p: int, f: int, fd: int, o: int) -> int => sys_call(9, a, l, p, f, fd, o)
```

Common numbers: `read 0, write 1, openat 257, close 3, ioctl 16, mmap 9,
munmap 11, getpid 39, gettid 186, nanosleep 35, exit_group 231`.

## Windows (`--exe` / `--dll`): abstract numbers

There is no syscall instruction to reach on Windows, so `nr` is a small
**sable-defined** number that the compiler routes onto a Win32 call at compile
time. `nr` must be a literal.

| nr | maps to | args `(a1..a6)` | returns |
|----|---------|-----------------|---------|
| 1 | `CreateFileA` | `(path, access, ...)` | handle, or `-1` |
| 2 | `ReadFile` | `(h, buf, len)` | bytes read, or `-1` |
| 3 | `WriteFile` | `(h, buf, len)` | bytes written, or `-1` |
| 4 | `CloseHandle` | `(h)` | `0` |
| 5 | `DeviceIoControl` | `(h, code, in, inlen, out, outlen)` | bytes returned, or `-1` |

`access` uses the `GENERIC_*` bits (`0x80000000` read, `0x40000000` write).
An open with write access uses `CREATE_ALWAYS`; read-only uses `OPEN_EXISTING`.

```c
var h = sys_call(1, "\\\\.\\PhysicalDrive0", 0, 0, 0, 0, 0)
var out = malloc(64)
var n = sys_call(5, h, 0x2D1080, 0, 0, out, 12)   // IOCTL_STORAGE_GET_DEVICE_NUMBER
sys_call(4, h, 0, 0, 0, 0, 0)
```

Any other `nr` is a compile error: `sys_call nr 9 is not mapped on windows (...)`.

## Freestanding (`--uefi`, `--bios`)

Rejected at compile time: `sys_call has no kernel to call in freestanding output`.

## Rules the compiler enforces

- exactly seven arguments, or `sys_call requires nr, a1, a2, a3, a4, a5, a6`
- on Windows, `nr` must be an integer literal — routing is a compile-time decision

## Writing a portable library on top

Keep the OS difference in one thin layer and let everything above it be shared.
The hidraw library in the `rodent` project does exactly this:

```c
// os.sb
fn os_open(path: str, write: bool) -> int {
    // elf: openat O_RDWR=2 / O_RDONLY=0. windows: GENERIC_WRITE / GENERIC_READ
    ...
}
```

Sable has no compile-time `#if` yet, so a portable file keeps two functions and
picks by target at runtime on the first call, or you keep two entry files that
`import` the same body. Pick whichever reads better for the tool.

## Why the ELF shim reads its stack args at +0x40

Win64 passes arg 5 at `[rsp+0x28]` from the *caller's* `call` instruction. Inside
the callee, after the return address and two register pushes (+0x18), that is
`[rsp+0x40]`. Args 6 and 7 follow at `+0x48` / `+0x50`. The syscall ABI wants
`r10` for arg 4, so the trampoline loads `r10` first, then shuffles `rdx/r8/r9`
into `rdi/rsi/rdx`, then fills `r8/r9` from the stack, then `mov rax, rcx; syscall`.

If you add a shim that takes more than four arguments, this is the arithmetic.

## Related

- `docs/builtins.md` — the full builtin table
- `examples/ffi.sb` — DLL FFI on Windows (the other way to reach the OS)
