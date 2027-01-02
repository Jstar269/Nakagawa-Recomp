# PROVENANCE.md — `third_party/adrenotools/`

libadrenotools opens a second copy of Android's own `libvulkan.so` inside an app and makes it load a
graphics driver the app names, without root. Nakagawa uses that part alone, for a driver the player adds
(#6474, [`docs/ANDROID_GPU_DRIVER.md`](../../docs/ANDROID_GPU_DRIVER.md)). It is built for arm64 Android
only (`android/app/gpu_driver.cmake`). No graphics driver is in this directory or anywhere else in the
repository.

## Upstream source

| | libadrenotools | liblinkernsbypass (its submodule) |
| --- | --- | --- |
| Home | `https://github.com/bylaws/libadrenotools` | `https://github.com/bylaws/liblinkernsbypass` |
| Pin | `8fae8ce254dfc1344527e05301e43f37dea2df80` (2024-09-10) | `aa3975893d83ef1bc84c321ec60c65fbf1287887` (2024-09-07), the commit libadrenotools names |
| Licence | BSD-2-Clause, Copyright (c) 2021 Billy Laws | BSD-2-Clause, the same text |

The pins were the newest commits of both repositories when imported on 2027-01-02. Both repositories carry
the same `LICENSE` bytes, so one copy is kept.

**Not imported, because of its licence:** upstream's `src/hook/kgsl.h` is Linux kernel code under
`GPL-2.0 WITH Linux-syscall-note`, which GPL-3.0-or-later code cannot take in. Only upstream's GPU memory
mapping and turbo clocks need it. Also not imported: `tools/qtimapper-shim/`, `file_redirect_hook.c`,
`gsl_alloc_hook.c`, `src/bcenabler.cpp` and `include/adrenotools/bcenabler.h`, which serve parts Nakagawa
does not have.

## File manifest

`linkernsbypass/` is upstream's `liblinkernsbypass` at the pin above; the other files are libadrenotools'.

| File | Kind | Upstream file | Upstream blob | SHA-256 in this tree |
| --- | --- | --- | --- | --- |
| `LICENSE` | imported byte-identical | `LICENSE` | `a8f664a745e96b3994e7bae2d72e6c98d457885e` | `7ea796e199e46093c2f5c391697bce5abeacd02b7216aa0a84e5839afb5584f3` |
| `driver.cpp` | imported + LOCAL DELTA | `src/driver.cpp` | `4ddee4aaa4050ef045949f398ddc006af3310f14` | `d05e4b814c48ea0a405ef55f2b24ceeaddcf25d54bdc1736ec42d9815f953680` |
| `driver.h` | imported + LOCAL DELTA | `include/adrenotools/driver.h` | `f81e8fe34dae38dee68118e8f8af38c2552975f8` | `332635e0696c9a68760b24c5311ddba7ff61c88b0d670497c8366564fa3d6366` |
| `hook_impl.cpp` | imported + LOCAL DELTA | `src/hook/hook_impl.cpp` | `50e79a946b80e5f9654798b65ba378f476d5faec` | `2efee18575967ba05a857757a17d1e7f170edc9cb2544599426313e5ad56a72a` |
| `hook_impl.h` | imported + LOCAL DELTA | `src/hook/hook_impl.h` | `2ce2471e1d780efed1e7dfbbd5da78be31542a5e` | `3f848b183454bd6f7156cc26bd133c6df58f4ace5d48f053ddfb7c98798c3c91` |
| `hook_impl_params.h` | imported + LOCAL DELTA | `src/hook/hook_impl_params.h` | `8a3bd1673e18912d34f976afcc61164faeb38e8f` | `a2fdfcaa4a1814f17ebef417ff7c44ed832a672e4fcdc579d43d3b0245046c30` |
| `main_hook.c` | imported + LOCAL DELTA | `src/hook/main_hook.c` | `067537f3246cb77aa064bf1836b5b3a33af95355` | `c735dd38478a59a917fbe33cf43df178b1389582d577603ac5f5eb9f215cba06` |
| `linkernsbypass/android_linker_ns.cpp` | imported + LOCAL DELTA | `android_linker_ns.cpp` | `3bd58992c26bb185196d723841e8a56f4dbdd386` | `bd6302da9afcb33ff5ee38fdbeff1af3d6f7507b97a587bbb0176f9ffcd00a06` |
| `linkernsbypass/android_linker_ns.h` | imported byte-identical | `android_linker_ns.h` | `77ec4005a54048e3f2eef482268317c2aa7a5af6` | `33943fcf302c09d7083a4c8f3e5660d76f13d5e34eacb404ba41e0250673fb60` |
| `linkernsbypass/elf_soname_patcher.cpp` | imported byte-identical | `elf_soname_patcher.cpp` | `db619ab534f33ba4b1dc7f70dbfcb09f73298333` | `5c3b935d2e1f6a716991174145b7999759042feee3636bec56b1bc87de51943f` |
| `linkernsbypass/elf_soname_patcher.h` | imported byte-identical | `elf_soname_patcher.h` | `0b2c186ffcf7eb1929345c68c9f8bf0ba63d767d` | `8a431b3765c57aee5f82362688503cdcefef3eb9fe5d35f18029dc8a5320dac9` |

`PROVENANCE.md` is this manifest (project-authored, GPL-3.0-or-later).

## Local deltas

- **Only the custom driver.** `driver.cpp`, `driver.h`, `hook_impl.cpp`, `hook_impl.h` and
  `hook_impl_params.h` keep upstream's route to a custom driver. File redirection, GPU memory mapping,
  turbo and the temporary folder for Android 9 and older are gone, and `priv.h`'s one declaration is not
  needed.
- **No silent way back.** Upstream loads the system's own driver when the custom one does not load, and the
  app never learns of it. Here that is an error with the linker's own reason (`HookImplParams::error`), and
  the caller decides.
- **No log lines.** Upstream's `hook_impl.cpp` writes each step to Android's log. Here the reason goes to
  `HookImplParams::error` alone.
- **No look at the driver file first.** Upstream's `driver.cpp` asks with `stat()` whether the custom driver is
  there. `GpuDrivers.java` has looked already, and a missing file is the linker's error here.
- **One copy of the hook.** Upstream's `hook_impl.cpp` also loads `libhook_impl.so` into the driver's own
  namespace and hands it the parameters. Its file redirection and GPU memory hooks need that copy, and they are
  gone. `driver.cpp` still loads it first into the hooks' namespace.
- **By path, not by name.** Upstream asks for the driver by file name. A driver with the name of one that is
  already in the process, such as `vulkan.adreno.so`, would then give that one back. The full path does not.
- **Only Vulkan drivers.** The hook passes every library whose name does not start with `vulkan.` to
  Android's own `android_dlopen_ext`.
- **Plain arrays in `HookImplParams`.** Each library links its own static C++ runtime, so no
  `std::string` crosses from one to the other.
- **No page that is both writable and executable.** To read and call the linker's hidden `dlopen`,
  upstream's `android_linker_ns.cpp` makes the page of `libdl.so` that holds `dlopen` writable and
  executable for the life of the process. It then asks the same for the page of its own local variable, on
  the thread's stack, where the function that variable points to was meant. Here the function's page is
  asked for, and both pages become readable and executable only, which is all the code needs.
- **Header notes.** Each changed file says under its copyright line what was changed. Upstream's `hook_impl.cpp` and
  `main_hook.c` have no licence or copyright lines: the SPDX and copyright lines at their head were added here, in the
  words of upstream's `driver.cpp`.
- **`main_hook.c`** has the header note and an `__ANDROID__` guard, because `make contrib-check` also compiles
  each changed C file on a PC, which has no `android/dlext.h`.
