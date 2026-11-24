# OS Kernels (Rust & C)

Rust bare-metal microkernel, Rust OS core library, Python kernel service layer and the Linux sched_class kernel module.

> One repository, one subproject. Part of a fine-grained portfolio extracted
> from the WeaveSummer monorepo (source commit `a68ec4a0ce57ee1e455592095faafa563aa9da41`).

## What is in here

| Component | Files | Size |
|---|---:|---:|
| `kernel_module` | 38 | 281 KiB |
| `weave-os-core` | 11 | 72 KiB |
| `weave-os-kernel` | 10 | 45 KiB |
| `weave_os_kernel` | 6 | 26 KiB |

65 files, 0.4 MiB.

## Quick start

```bash
git clone https://github.com/yuhang997613/os-kernels.git
cd os-kernels
python verify.py
```

## Verification

`python verify.py` checks every file hash in `PROVENANCE.json`, compiles the
Python sources and resolves README links. CI runs the same check.

## Provenance

Extracted from the WeaveSummer monorepo at commit `a68ec4a0ce57ee1e455592095faafa563aa9da41`. Every file's
source path, source hash and export hash is recorded in `PROVENANCE.json`.

## License

MIT.
