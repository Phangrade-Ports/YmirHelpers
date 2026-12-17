#include "snapshot.hpp"

// The legacy SDL serializer initializes both bounds in all four cases
// of a masked two-bit switch. MSVC cannot prove exhaustiveness.
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4701)
#endif
#include "../ymir-sdl3/src/serdes/cereal_savestate.hpp"
#ifdef _MSC_VER
#pragma warning(pop)
#endif
#include <cereal/archives/binary.hpp>
#include <cereal/archives/portable_binary.hpp>

#include <ymir/util/data_ops.hpp>

#include <algorithm>
#include <cstring>
#include <sstream>

namespace qa {
using namespace ymir::savestate;

// The machine chunks use fixed-width fields, without host padding, pointers or
// archive headers. Freeze the peripheral field order independently of YMS0.
constexpr uint32 wireVersion = 18;

std::string EncodeNative(SaveState &state) {
    std::ostringstream bytes;
    cereal::PortableBinaryOutputArchive archive(bytes);
    archive(state);
    return std::move(bytes).str();
}

static void DecodeNative(const std::string &bytes, SaveState &state) {
    std::istringstream stream(bytes);
    cereal::PortableBinaryInputArchive archive(stream);
    archive(state);
    if (stream.peek() != EOF)
        throw std::runtime_error("Trailing YMS0 data");
}

static void BootTemplate(ymir::Saturn &saturn, SaveState &state) {
    // Load() has already reset the machine. Stop at the first WRAM-H
    // execution barrier after the IPL has installed the service table.
    for (unsigned frame = 0; frame < 600; ++frame) {
        saturn.RunFrame();
        const uint32 pc = saturn.masterSH2.GetProbe().PC() & 0x1fffffff;
        if (pc >= 0x06000000 && pc < 0x06100000 && saturn.mainBus.Peek<uint32>(0x06000340)) {
            saturn.SaveState(state);
            return;
        }
    }
    throw std::runtime_error("IPL did not reach the WRAM entry barrier");
}

static void ScanCommands(VDPSaveState &v) {
    auto &clip = v.renderer.vdp1State;
    uint32 pc = 0, ret = UINT32_MAX;
    for (size_t n = 0; n < v.VRAM1.size() / 32; ++n) {
        auto word = [&](uint32 at) { return util::ReadBE<uint16>(&v.VRAM1[pc + at]); };
        const VDP1Command::Control ctrl{.u16 = word(0)};
        if (ctrl.end)
            break;
        if (!ctrl.skip) {
            using enum VDP1Command::CommandType;
            switch (ctrl.command) {
            case UserClipping:
            case UserClippingAlt:
                clip.userClipX0 = word(0x0c) & 0x1fff;
                clip.userClipY0 = word(0x0e) & 0x1fff;
                clip.userClipX1 = word(0x14) & 0x1fff;
                clip.userClipY1 = word(0x16) & 0x1fff;
                break;
            case SystemClipping:
                clip.sysClipH = word(0x14) & 0x1fff;
                clip.sysClipV = word(0x16) & 0x1fff;
                break;
            case SetLocalCoordinates:
                clip.localCoordX = bit::sign_extend<13>(word(0x0c));
                clip.localCoordY = bit::sign_extend<13>(word(0x0e));
                break;
            default: break;
            }
        }
        if (pc == (uint32{v.regs1.COPR} << 3))
            break;
        using enum VDP1Command::JumpType;
        const uint32 next = (pc + 32) & 0x7ffff;
        switch (ctrl.jumpMode) {
        case Next: pc = next; break;
        case Call:
            if (ret == UINT32_MAX)
                ret = next;
            [[fallthrough]];
        case Assign: pc = (word(2) << 3) & 0x7ffe0; break;
        case Return:
            pc = ret == UINT32_MAX ? next : ret;
            ret = UINT32_MAX;
            break;
        }
    }
}

template <class Archive>
static void VideoChunk(Archive &ar, VDPSaveState &v, bool timing) {
    constexpr bool reading = Archive::is_loading::value;
    std::array<uint8, 4096> cram;
    auto &r = v.regs1;
    auto &s = v.regs2;
    auto mapCram = [&]() {
        auto &map = kVDP2CRAMAddressMapping[(s.RAMCTL >> 13) & 1];
        for (size_t i = 0; i < cram.size(); ++i) {
            if constexpr (reading)
                v.CRAM[map[i]] = cram[i];
            else
                cram[i] = v.CRAM[map[i]];
        }
    };
    if constexpr (!reading)
        mapCram();
    ar(v.VRAM1, v.FBRAM, v.VRAM2, cram);
    // Register images are guest-order words. VDP2 omits two reserved
    // words in its dense SaveState register array.
    auto regs = [&](auto &block, size_t length, bool vdp2) {
        size_t pos = 0;
        for (size_t off = 0; off < length; off += 2) {
            const bool hole = vdp2 && (off == 0x0c || off == 0xfe);
            uint16 word = 0;
            auto bytes = reinterpret_cast<uint8 *>(&block) + pos;
            if constexpr (!reading)
                if (!hole) std::memcpy(&word, bytes, 2);
            std::array<uint8, 2> be{};
            util::WriteBE<uint16>(be.data(), word);
            ar(be);
            if (!hole) {
                if constexpr (reading) {
                    word = util::ReadBE<uint16>(be.data());
                    std::memcpy(bytes, &word, 2);
                }
                pos += 2;
            }
        }
    };
    static_assert(offsetof(VDPSaveState::VDP1RegsSaveState, MODR) == 18);
    static_assert(offsetof(VDPSaveState::VDP2RegsSaveState, COBB) == 0x11a);
    regs(r, 20, false);
    regs(s, 0x120, true);
    ar(v.displayFB);
    if constexpr (reading) {
        if (v.displayFB > 1)
            throw std::runtime_error("Invalid VDP1 framebuffer index");
        // Compact register dumps can leave read-only MODR blank. Ymir
        // loads its mirror bits last, which would undo TVMR and FBCR
        // (notably the 8-bit framebuffer in wide interlaced games).
        if (!timing && !r.MODR)
            r.MODR = static_cast<uint16>(0x1000u | (r.TVMR & 15u) | ((r.FBCR & 0x1eu) << 3));
        mapCram();
        r.nextCommandAddress = r.COPR << 3;
        s.displayEnabledLatch = (s.TVMD & 0x8000) != 0;
        s.borderColorModeLatch = (s.TVMD & 0x100) != 0;
        v.vdp1State = {};
        ScanCommands(v);
    }
    if (timing) {
        auto &d = v.vdp1State;
        ar(v.HPhase, v.VPhase, d.drawing, d.doDisplayErase, d.doVBlankErase, d.spilloverCycles, d.timingPenalty);
        ar(r.FBCRChanged, r.eraseWriteValueLatch, r.eraseX1Latch, r.eraseY1Latch, r.eraseX3Latch, r.eraseY3Latch,
           r.nextCommandAddress, s.displayEnabledLatch, s.borderColorModeLatch, s.VCNTLatch,
           v.renderer.vdp1State.doubleV);
    }
}

template <class Archive>
static void AudioChunk(Archive &ar, ymir::Saturn &saturn, SCSPSaveState &s, bool timing) {
    // Side-effect-free SCSP register access decodes the slot bitfields, DSP
    // coefficients and program without executing DMA or advancing a sample.
    uint16 scipd = 0, mcipd = 0;
    for (uint32 i = 0; i < 4096; i += 2) {
        std::array<uint8, 2> word{};
        if constexpr (Archive::is_saving::value)
            util::WriteBE<uint16>(word.data(), saturn.mainBus.Peek<uint16>(0x05b00000 + i));
        ar(word);
        if constexpr (Archive::is_loading::value) {
            const uint16 value = util::ReadBE<uint16>(word.data());
            if (i == 0x420)
                scipd = value;
            else if (i == 0x42c)
                mcipd = value;
            else
                saturn.mainBus.Poke<uint16>(0x05b00000 + i, value);
        }
    }
    if constexpr (Archive::is_loading::value) {
        saturn.SCSP.SaveState(s);
        // Bus writes to these status registers only affect the software IRQ.
        s.SCIPD = scipd;
        s.MCIPD = mcipd;
    }
    ar(s.m68k, s.m68kEnabled);
    if (timing) {
        ar(s.cddaBuffer, s.cddaReadPos, s.cddaWritePos, s.cddaReady, s.m68kSpilloverCycles);
        for (auto &slot : s.slots)
            serialize(ar, slot, wireVersion);
        ar(s.KYONEX, s.KYONEXExec, s.suppressSlotEnd, s.MVOL, s.DAC18B, s.MEM4MB, s.MSLC, s.timers);
        ar(s.MCIEB, s.MCIPD, s.SCIEB, s.SCIPD, s.SCILV, s.DEXE, s.DDIR, s.DGATE, s.DMEA, s.DRGA, s.DTLG);
        ar(s.SOUS, s.soundStackIndex);
        serialize(ar, s.dsp, wireVersion);
        ar(s.m68kCycles, s.sampleCounter, s.lfsr, s.currSlot, s.out);
        ar(s.midiInputBuffer, s.midiInputReadPos, s.midiInputWritePos, s.midiInputOverflow, s.midiOutputBuffer,
           s.midiOutputSize, s.expectedOutputPacketSize);
    }
}

template <class Archive>
static void IoChunk(Archive &ar, SaveState &s) {
    auto &h = s.system.WRAMHigh;
    uint32 slave = util::ReadBE<uint32>(&h[0x250]), mask = util::ReadBE<uint32>(&h[0x26c]);
    ar(s.system.slaveSH2Enabled, s.system.clockSpeed, slave, mask);
    if constexpr (Archive::is_loading::value) {
        util::WriteBE<uint32>(&h[0x250], slave);
        util::WriteBE<uint32>(&h[0x26c], mask);
    }
    serialize(ar, s.scu, wireVersion);
    serialize(ar, s.smpc, wireVersion);
    serialize(ar, s.cdif, wireVersion);
    serialize(ar, s.cdblock, s, wireVersion);
}

template <class Archive>
static void Timing(Archive &ar, SaveState &s) {
    serialize(ar, s.scheduler, wireVersion);
    ar(s.msh2SpilloverCycles, s.ssh2SpilloverCycles, s.msh2StallPending, s.msh2StallCycles);
}

template <class Archive>
static void CpuChunk(Archive &ar, SH2SaveState &s, bool full) {
    if (full) {
        serialize(ar, s, wireVersion);
    } else {
        ar(s.R, s.PC, s.PR, s.MACL, s.MACH, s.SR, s.GBR, s.VBR);
        s.delaySlot = s.sleep = false;
        s.intrAllow = s.forceFetchOpcodes = true;
        s.wbReg = 0xff;
        s.cache = {};
    }
}

void EncodeMachine(ymir::Saturn &saturn, SaveState &s, Chunks &chunks) {
    auto emit = [&](const char *tag, auto write) {
        std::ostringstream stream;
        cereal::BinaryOutputArchive ar(stream);
        write(ar);
        chunks[tag] = std::move(stream).str();
    };
    emit("CPU0", [&](auto &ar) { CpuChunk(ar, s.msh2, true); });
    emit("CPU1", [&](auto &ar) { CpuChunk(ar, s.ssh2, true); });
    emit("RAM0", [&](auto &ar) { ar(s.system.WRAMLow); });
    emit("RAM1", [&](auto &ar) { ar(s.system.WRAMHigh); });
    emit("VRAM", [&](auto &ar) { VideoChunk(ar, s.vdp, true); });
    emit("ARAM", [&](auto &ar) { ar(s.scsp.WRAM); });
    emit("AUD0", [&](auto &ar) { AudioChunk(ar, saturn, s.scsp, true); });
    emit("MMIO", [&](auto &ar) { IoChunk(ar, s); });
    emit("TIME", [&](auto &ar) { Timing(ar, s); });
}

// The native Saturn kit stores ordinary subroutine addresses directly in
// the SCU vector slots. Hardware needs the IPL entry stubs to acknowledge
// the interrupt, call the subroutine and return from the exception.
static void RestoreKitVectors(auto &h, const std::array<uint8, 0xa00> &ipl) {
    if (util::ReadBE<uint32>(&h[0x300]) != 0xe00 || util::ReadBE<uint32>(&h[0x304]) != 0xe04 ||
        !std::all_of(h.begin() + 0x600, h.begin() + 0xa80, [](uint8 b) { return b == 0; }))
        return; // Native images and already completed snapshots own this area.

    // Only use a matching IPL layout. The default callback is RTS, NOP.
    if (util::ReadBE<uint32>(&ipl[0x100]) != 0x06000840 || util::ReadBE<uint32>(&ipl[0x83c]) != 0x000b0009)
        return;
    std::copy(ipl.begin() + 0x600, ipl.end(), h.begin() + 0x600);
    for (size_t offset = 0; offset < 0x200; offset += 4) {
        const auto handler = util::ReadBE<uint32>(&h[offset]);
        const bool scu = (offset >= 0x100 && offset < 0x138) || (offset >= 0x140 && offset < 0x180);
        if (scu)
            util::WriteBE<uint32>(&h[0xa00 + offset - 0x100], handler ? handler : 0x0600083cu);
        if (scu || !handler)
            std::copy_n(ipl.begin() + offset, 4, h.begin() + offset);
    }
}

static void Merge(ymir::Saturn &saturn, SaveState &s, const Chunks &chunks, bool tcCall) {
    auto read = [&](const char *tag, auto decode) {
        const auto &bytes = chunks.at(tag);
        std::istringstream stream(bytes);
        cereal::BinaryInputArchive ar(stream);
        decode(ar, bytes.size());
        if (stream.peek() != EOF)
            throw std::runtime_error(fmt::format("Unexpected {} chunk length", tag));
    };
    auto copy = [&](const char *tag, auto &bank) {
        const auto &data = chunks.at(tag);
        if (data.size() != bank.size())
            throw std::runtime_error(fmt::format("Invalid {} size", tag));
        std::memcpy(bank.data(), data.data(), data.size());
    };
    auto &h = s.system.WRAMHigh;
    std::array<uint8, 0xa00> ipl;
    std::copy_n(h.begin(), ipl.size(), ipl.begin());
    copy("RAM0", s.system.WRAMLow);
    copy("RAM1", h);
    // Retail IPL interrupt handlers consult a writable IMS shadow at 0x348.
    // Keep the IPL service pointers, but restore this word or VDP1 IRQs
    // remain masked even when the SCU itself has been re-enabled.
    const auto ims = util::ReadBE<uint32>(&h[0x348]);
    if (tcCall && chunks.at("CPU0").size() == 92)
        RestoreKitVectors(h, ipl);
    std::copy_n(ipl.begin() + 0x200, 0x200, h.begin() + 0x200);
    read("CPU0", [&](auto &ar, size_t n) { CpuChunk(ar, s.msh2, n != 92); });
    read("CPU1", [&](auto &ar, size_t n) { CpuChunk(ar, s.ssh2, n != 92); });
    if (tcCall)
        s.msh2.MACH = s.msh2.MACL = 0;
    read("VRAM", [&](auto &ar, size_t n) { VideoChunk(ar, s.vdp, n != 0x181135); });
    read("MMIO", [&](auto &ar, size_t) { IoChunk(ar, s); });
    util::WriteBE<uint32>(&h[0x348], (ims >> 16) == 0xffff ? ims : 0xffff4000u | s.scu.intrMask);
    if (s.msh2.forceFetchOpcodes) {
        // A short CPU0 has no on-chip interrupt state. Reassert the SCU
        // line already pending at the safe point, before the first poll.
        auto &ic = s.msh2.intc;
        constexpr auto irl = static_cast<uint8>(ymir::sh2::InterruptSource::IRL);
        ic.ICR |= 1;
        ic.pendingLevel = ic.levels[irl] = s.scu.pendingIntrLevel & 15;
        ic.pendingSource = ic.pendingLevel ? irl : 0;
        ic.extVec = ic.vectors[irl] = 0x40 + (s.scu.pendingIntrIndex & 31);
    }
    if (chunks.contains("TIME"))
        read("TIME", [&](auto &ar, size_t) { Timing(ar, s); });
    else
        s.smpc.rtcSysClockCount = s.scheduler.currCount;
    read("AUD0", [&](auto &ar, size_t n) { AudioChunk(ar, saturn, s.scsp, n != 4096 + 80); });
    copy("ARAM", s.scsp.WRAM);
}

void ApplySnapshot(ymir::Saturn &saturn, const Chunks &chunks, const Options &o) {
    auto state = std::make_unique<SaveState>();
    if (chunks.contains("YMS0")) {
        DecodeNative(chunks.at("YMS0"), *state);
    } else {
        BootTemplate(saturn, *state);
        Merge(saturn, *state, chunks, o.tcCall);
        // Portable register dumps can omit the read-only PAL strap. VDP2
        // uses it to select the vertical resolution table for TVMD.
        auto &status = state->vdp.regs2.TVSTAT;
        const bool pal = saturn.GetVideoStandard() == ymir::core::config::sys::VideoStandard::PAL;
        status = static_cast<uint16>((status & ~1u) | (pal ? 1u : 0u));
        // Compact dumps omit beam timing. The boot template resumes at
        // BlankingAndSync, not line zero of the active display.
        auto &regs = state->vdp.regs2;
        if (chunks.at("VRAM").size() == 0x181135 && !regs.VCNT && !(regs.TVMD & 4)) {
            const unsigned mode = (regs.TVMD >> 4) & (pal ? 3u : 1u);
            regs.VCNT = static_cast<uint16>((pal ? 256u : 232u) + 8u * std::min(mode, 2u));
        }
    }
    state->smpc.rtcTimestamp = o.rtc;
    std::array<bool, 256> seen{};
    for (const auto &event : state->scheduler.events) {
        if (seen[event.id] || !event.countNumerator || !event.countDenominator)
            throw std::runtime_error("Invalid machine scheduler");
        seen[event.id] = true;
    }
    for (auto *cpu : {&state->msh2, &state->ssh2}) {
        if (cpu->intc.pendingSource >= cpu->intc.levels.size() || cpu->intc.pendingLevel > 16)
            throw std::runtime_error("Invalid SH-2 interrupt state");
    }
    if (state->vdp.displayFB > 1 || state->vdp.regs1.nextCommandAddress >= state->vdp.VRAM1.size() ||
        state->vdp.renderer.vdp1State.doubleV > 1 || !saturn.LoadState(*state, /*skipROMChecks=*/true))
        throw std::runtime_error("Saturn rejected snapshot state or disc");
}

} // namespace qa
