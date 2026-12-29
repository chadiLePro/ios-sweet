# Building and packaging the A52Q kernel (Linux or WSL)

Status 2026-12-29: both scripts are new and have not been tested.

Neither script writes to a phone. A built image is untested until it has booted.

## 1. Kernel

`tools/a52q_build_kernel.sh ARTIFACT_DIR WORK_DIR LLVM18_BIN LD64 [BASE_COMMIT]`

This recompiles the A52 units and links them into an earlier full build. It is an
incremental build, not a clean one. It needs:

- `ARTIFACT_DIR`: the unpacked artifact of a full Mac build made by
  `.github/workflows/xnu-a52q.yml` (kernel, `.link/` object archive, `buildtree.tgz`,
  `a52q-overlay.json`, `libfirehose_kernel.a`, `SHA256SUMS`). GitHub keeps it for a few
  days only. It is not in git. Without a saved copy, run that workflow again.
- `BASE_COMMIT`: the commit that build was made from. Default `6db3a4d` (run 241).
- LLVM 18 (`clang`, `llvm-ar`, `llvm-objdump`; 18.1.3 was used) and conda-forge's
  `ld64_osx-arm64` 956.6 with `cctools_osx-arm64` 1030.6.3. If LLVM is unpacked
  rather than installed, set `LD_LIBRARY_PATH` to its libraries.

Changes outside the units listed in `tools/a52q_local_relink.py` are refused: they
need a full Mac build.

## 2. BOOT image

`python3 tools/a52q_build_boot.py --help` lists the inputs. It needs
`gcc-aarch64-linux-gnu`. `tools/mkbootimg.py` is AOSP's (Apache 2.0).

These inputs are private or Apple's and are deliberately not in git: the files captured
from the phone, its GPU firmware, the diagnostic logs, and the iOS root and `/var` images
with their records. Without them no iOS BOOT image can be made.

Each kernel hash gets its own root and `/var` plan, so rebuild BOOT after every kernel
change. Every iOS start needs a clean `/var` equal to the one in the plan.

## 3. Reference result (V89r40, source `xnu/`, `shim/` and `tools/` of 2026-12-29)

- kernel `134000fbc319e79152fbbca54ab0e7094397162eb8e1836b2d566acf027da89e`
- BOOT `502af4db3a8823e8fdef40f7bd0f8e2c96eed206a7f98124ab8a08af276ab9a5`
