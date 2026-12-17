# ymir-qa

This optional CLI runs Ymir's software renderer and SCSP synchronously with the SH-2s. It uses a virtual RTC starting at 2000-01-01 UTC, a fresh formatted in-memory backup RAM and an idle control pad on port 1. It creates no display or audio device.

## Windows build

Use an x64 Visual Studio developer shell with CMake 3.28 or newer, Ninja and the Windows SDK's `dxc` on PATH. Run these commands from the repository root.

```powershell
git submodule update --init -- vendor/mio vendor/fmt vendor/concurrentqueue/concurrentqueue vendor/xxHash/xxHash vendor/libchdr/libchdr vendor/stb/stb vendor/wil
cmake -S . -B build-qa -G Ninja -DCMAKE_BUILD_TYPE=Release -DYmir_LIBRARY_ONLY=ON -DYmir_ENABLE_QA=ON -DYmir_DEV_BUILD=OFF -DYmir_ENABLE_IPO=OFF -DYmir_EXTRA_INLINING=OFF -DCMAKE_DISABLE_FIND_PACKAGE_Vulkan=ON
cmake --build build-qa --target ymir-qa
```

The QA target uses Windows CNG for SHA-256 and Cabinet for XPRESS. Other platforms require OpenSSL libcrypto and support raw and LZ4 chunks. CMake uses installed cereal and nlohmann_json packages and the vendored LZ4 target when available. The first configure fetches pinned, hash-checked sources for any missing dependencies.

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

## Snapshot lockstep

These commands save two independent fixtures at the same end-of-frame boundary, then compare their 30-frame continuations. Use new snapshot paths and empty output directories. Use the same BIOS and disc for capture and restore.

```powershell
& $exe --bios bios.bin --qa-export-dir boot --qa-vblanks 1800 `
    --qa-save-snapshot machine.qasnap --qa-save-ymir native.qasnap disc.cue
foreach ($kind in "machine","native") {
    & $exe --bios bios.bin --qa-export-dir $kind --qa-load-snapshot "$kind.qasnap" `
        --qa-step-frames 30 --qa-pass-dump-frame 15 disc.cue
}
python apps/ymir-qa/verify.py machine native
```

Snapshot runs enable draws, audio, RAM deltas and every frame PNG by default. Use `--qa-png-every` to reduce PNG frequency. The load timer covers file verification, media initialization, the hardware path's IPL boot and state restore. The machine is synchronous and remains paused until the first step. The first exported vblank is 1, corresponding to `snapshot_base_vblank + 1`. Pass numbers are relative.

For player 1, `--qa-input slice.ptrec` overrides embedded `PADS`. PORTREC1 section 1 contains 16-byte events with a little-endian index, relative vblank, 16-bit active-high button mask and six axis bytes. The last event at or before each step supplies the pad. Bits 0 through 10 select C, B, A, Start, up, down, left, right, Z, Y, X. Bits 14 and 15 or trigger bytes 12 and 13 at 128 or higher select L and R. The other controller ports stay disconnected.

### Saturn machine payloads

The shared QASNAP01 header and directory use version 1, console 5, tier 1 and span 0. Each tag occurs once. Payloads start on 16-byte boundaries. The 32-byte SHA-256 covers all preceding bytes, including padding. The loader limits stored and expanded data to 64 MiB each. Use trusted captures. The checksum detects corruption and does not authenticate the producer.

The shared specification names the hardware fields but leaves their inner packing open. This helper uses the following sub-version 1 layout. The capture commands above produce reference files for emitter development. Integers use little-endian order without alignment padding unless marked BE. For complex peripherals the precise field order is defined by the version 18 serializers in `../ymir-sdl3/src/serdes/cereal_savestate.hpp` and the calls in `snapshot_codec.cpp`. There are no process addresses or raw C++ objects on disk.

| Tag | Contents in order |
| --- | --- |
| META | UTF-8 JSON. Integer `base_vblank` matches the header. `rtc_seed` supplies the virtual RTC if the header timestamp is zero. Inclusive hex `ignore_ram_ranges` are zeroed only for page hashing. A supplied disc header SHA-256 must match the mounted media. |
| CPU0, CPU1 | Master and slave SH-2. Each starts with 23 u32 words, R0–R15, PC, PR, MACL, MACH, SR, GBR, VBR. The full 5,453-byte form includes the v18 pipeline, timers, DMAC, INTC and cache. The 92-byte form refetches opcodes at a non-delay-slot safe point. At `tc_call` the master MAC is cleared. |
| RAM0, RAM1 | 1 MiB BE WRAML and 1 MiB BE WRAMH. The loader keeps the IPL service table at 0x06000200–0x060003ff, applies the slave entry and BIOS mirror from MMIO and restores the writable IRQ shadow at 0x06000348. |
| VRAM | BE VDP1 VRAM (512 KiB), both framebuffers (256 KiB each), VDP2 VRAM (512 KiB), bus-order CRAM (4 KiB), ten VDP1 register words from TVMR through MODR excluding ENDR and the reserved word, VDP2 register image (0x120 bytes including holes), display buffer index (u8). Optional 48-byte timing tail. The command scan follows links through COPR to reconstruct clipping and local coordinates. |
| ARAM | 512 KiB BE SCSP sound RAM. |
| AUD0 | BE 4 KiB SCSP register image including DSP RAM, then D0–D7, A0–A7, inactive SP and PC (u32), SR and two prefetched words (u16), interrupt level and enabled flag (u8). For HLE effects supply zero MPRO. The full form adds CDDA, voice envelopes, timers, interrupts, DSP, sample and MIDI state. |
| MMIO | Slave enabled (u8), clock selector (u32, 0 for 320 or 1 for 352), WRAMH words at offsets 0x250 and 0x26c (u32 each), then v18 SCU including DSP, SMPC, CD interface and CD block with filters, sector buffers and partitions. |
| TIME | Optional 208-byte scheduler and SH-2 spillover state. Omitting this or the device timing fields can change execution timing and audio sample counts. Use the full forms for exact replay. |
| YMS0 | Alternative to the hardware chunks. Contains a single Ymir SaveState serialized by cereal PortableBinaryOutputArchive, including its endian and version fields. If present it takes precedence. |

## Accuracy settings

The helper runs the synchronous software VDP1/VDP2, SCSP and SH-2s with SH-2 cache emulation on, the CD drive at its real 2x speed, the SH-2 clock at 100%, weave interlace and plain meshes (no VDP enhancements). Cache emulation moves CPU timing: `cpu_digest` values and the audio sample count differ from captures made without it, while frames and VDP1 draws stay identical on the Saturn Bomberman snapshot. CD block LLE needs the CD block ROM, which the helper does not load.
