# ymir-qa

This optional CLI runs Ymir's software renderer and SCSP synchronously with the SH-2s. It uses a virtual RTC starting at 2000-01-01 UTC, a fresh formatted in-memory backup RAM and an idle control pad on port 1. It creates no display or audio device.

## Windows build

Use an x64 Visual Studio developer shell with CMake 3.28 or newer, Ninja and the Windows SDK's `dxc` on PATH. Run these commands from the repository root.

```powershell
git submodule update --init -- vendor/mio vendor/fmt vendor/concurrentqueue/concurrentqueue vendor/xxHash/xxHash vendor/libchdr/libchdr vendor/stb/stb vendor/wil
cmake -S . -B build-qa -G Ninja -DCMAKE_BUILD_TYPE=Release -DYmir_LIBRARY_ONLY=ON -DYmir_ENABLE_QA=ON -DYmir_DEV_BUILD=OFF -DYmir_ENABLE_IPO=OFF -DYmir_EXTRA_INLINING=OFF -DCMAKE_DISABLE_FIND_PACKAGE_Vulkan=ON
cmake --build build-qa --target ymir-qa
```

The QA target uses Windows CNG for SHA-256. On other platforms it requires OpenSSL libcrypto.

## Capture

Provide your own 512 KiB BIOS and CUE or CHD image. Choose a new or empty output directory.

```powershell
$exe = ".\build-qa\apps\ymir-qa\ymir-qa.exe"
& $exe --bios bios.bin --qa-export run1 --qa-vblanks 1260 --qa-png-every 150 `
    --qa-ram-deltas --qa-audio --qa-draws --qa-pass-dump-frame 1250 disc.cue
```

Frame numbers start at 1. `--qa-max-frames` aliases `--qa-vblanks`. The last frame and the requested pass frame always get a PNG, in addition to multiples of `--qa-png-every`. A completed capture publishes `meta.json` and its alias `manifest.json` after all streams close.

* `vblank_digests.jsonl` contains both SH-2s' combined register digest and a RAM packet index. `ram4k_pages.bin` uses one PRAM4K01 region so a reader can resolve both banks with one packet per vblank. The baseline spans the physical address range from 0x00200000 to 0x060fffff. Only the 256 pages at each of 0x00200000 and 0x06000000 contain hashes. The gap has zero entries. Subsequent packets contain only changed hashes. `--qa-ram-deltas` adds JSON lines with physical addresses, including the initial 512 pages.
* `--qa-audio` captures signed 16-bit little-endian stereo at 44,100 Hz to WAV and raw PCM with `audio.json`. The digest stream counts stereo sample frames at guest vblank boundaries.
* `--qa-draws` logs VDP1 draw commands before clipping in execution order, followed by a present record each vblank. Drawing and display can use different framebuffers. Command and texture offsets are bytes relative to VDP1 VRAM. Coordinates include local offsets and sprite scaling. `vdp2_layers_mask` contains BGON bits 0 through 5.
* `--qa-pass-dump-frame` captures sprite, NBG0, NBG1, NBG2, NBG3 and RBG0 scanlines before priority blending, plus the final composite. NBG0 shares its hardware slot with RBG1. The preceding field supplies alternate lines in interlaced modes. `changed_pixels` counts RGBA differences from transparent clear for each isolated layer and RGB differences from black for the composite. Overlapping layers can each cover the same pixel.

## Check

Repeat the full capture into `run2`. Python 3.11 or newer can check packet offsets, RAM folds, audio digests, draw bounds, pass dimensions, composite identity and byte-for-byte repeatability.

```powershell
python apps/ymir-qa/verify.py run1 run2
```

Keep captures outside the source tree. They may contain game images, audio and identifying metadata.
