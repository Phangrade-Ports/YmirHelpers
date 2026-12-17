#include "snapshot.hpp"

#include <ymir/media/loader/loader.hpp>

#include <charconv>
#include <chrono>
#include <iostream>
#include <memory>

namespace qa {

constexpr std::string_view usage =
    "ymir-qa --bios FILE --qa-export-dir DIR (--qa-vblanks N | --qa-load-snapshot FILE.qasnap --qa-step-frames K)\n"
    "        [--qa-ram-deltas] [--qa-audio] [--qa-draws] [--qa-pass-dump-frame N] DISC.cue|DISC.chd\n"
    "        [--qa-png-every N] [--qa-input slice.ptrec]\n"
    "        [--qa-save-snapshot FILE.qasnap] [--qa-save-ymir FILE.qasnap]\n"
    "Use an empty output directory. --qa-max-frames is an alias for --qa-vblanks.\n";

static Options Parse(int argc, char **argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        auto value = [&]() {
            if (++i >= argc) {
                throw std::runtime_error(fmt::format("Missing value for {}", arg));
            }
            return argv[i];
        };
        auto number = [&]() {
            std::string_view s = value();
            uint32 n;
            auto [end, err] = std::from_chars(s.data(), s.data() + s.size(), n);
            if (err != std::errc{} || end != s.data() + s.size() || n == 0) {
                throw std::runtime_error(fmt::format("Expected a positive integer for {}", arg));
            }
            return n;
        };
        if (arg == "--bios") {
            o.bios = value();
        } else if (arg == "--qa-export" || arg == "--qa-export-dir") {
            o.root = value();
        } else if (arg == "--qa-load-snapshot") {
            o.snapshot = value();
        } else if (arg == "--qa-input") {
            o.input = value();
        } else if (arg == "--qa-save-snapshot") {
            o.saveMachine = value();
        } else if (arg == "--qa-save-ymir") {
            o.saveNative = value();
        } else if (arg == "--qa-step-frames" || arg == "--qa-vblanks" || arg == "--qa-max-frames") {
            o.frames = number();
        } else if (arg == "--qa-png-every") {
            o.interval = number();
        } else if (arg == "--qa-pass-dump-frame") {
            o.pass = number();
        } else if (arg == "--qa-audio") {
            o.audio = true;
        } else if (arg == "--qa-ram-deltas") {
            o.deltas = true;
        } else if (arg == "--qa-draws") {
            o.draws = true;
        } else if (arg == "--volume") {
            if (std::string_view(value()) != "0")
                throw std::runtime_error("ymir-qa accepts only --volume 0");
        } else if (arg == "--headless" || arg == "--qa-headless") {
            continue;
        } else if (arg.starts_with('-') || !o.disc.empty()) {
            throw std::runtime_error(fmt::format("Unexpected argument {}", arg));
        } else {
            o.disc = arg;
        }
    }
    if (!o.frames || o.root.empty() || o.bios.empty() || o.disc.empty() || o.pass > o.frames) {
        throw std::runtime_error(std::string(usage));
    }
    if (!o.snapshot.empty()) {
        o.audio = o.deltas = o.draws = true;
        if (!o.interval)
            o.interval = 1;
    }
    for (const auto &path : {o.saveMachine, o.saveNative})
        if (!path.empty() && (fs::exists(path) || o.saveMachine == o.saveNative))
            throw std::runtime_error("Snapshot destinations must be new and distinct");
    return o;
}

static std::string Load(ymir::Saturn &saturn, const Options &options) {
    auto &config = saturn.configuration;
    config.swRenderer.threadedVDP1 = false;
    config.swRenderer.threadedVDP2 = false;
    config.swRenderer.threadedDeinterlacer = false;
    config.audio.threadedSCSP = false;
    config.rtc.mode = ymir::core::config::rtc::Mode::Virtual;
    // Maximum accuracy: the SH-2 caches are emulated (the console has them), the CD drive reads at
    // the real 2x speed (the SH-2 clock factor stays at its 100% default).
    config.system.emulateSH2Cache = true;
    config.cdblock.readSpeedFactor = 2;

    std::vector<uint8> rom(ymir::sys::kIPLSize);
    std::ifstream bios(options.bios, std::ios::binary);
    if (!bios.read(reinterpret_cast<char *>(rom.data()), rom.size()) || bios.peek() != EOF) {
        throw std::runtime_error("Expected a readable 512 KiB Saturn BIOS");
    }
    saturn.LoadIPL(std::span<uint8, ymir::sys::kIPLSize>{rom});
    ymir::bup::BackupMemory backup;
    backup.CreateInMemory(ymir::sys::kInternalBackupRAMSize);
    if (!saturn.mem.SetInternalBackupRAM(std::move(backup))) {
        throw std::runtime_error("Cannot initialize internal backup RAM");
    }

    ymir::media::Disc disc;
    auto message = [](ymir::media::MessageType type, const std::string &msg) {
        if (type == ymir::media::MessageType::Error) {
            std::cerr << msg << '\n';
        }
    };
    if (!ymir::media::LoadDisc(options.disc, disc, false, message) || disc.sessions.empty() || !disc.header.IsValid()) {
        throw std::runtime_error("Cannot load Saturn disc");
    }
    const auto &session = disc.sessions.front();
    const auto &track = session.tracks.at(session.firstTrackIndex);
    std::array<uint8, 2048> sector;
    if (!track.ReadSectorUserData(track.index01FrameAddress, sector)) {
        throw std::runtime_error("Cannot read disc header");
    }
    saturn.LoadDisc(std::move(disc));
    saturn.SMPC.GetPeripheralPort1().ConnectControlPad();
    ymir::smpc::PersistentSMPCData settings{};
    settings.STE = true; // Clock initialized, no interactive date prompt.
    settings.rtc.timestamp = options.rtc;
    saturn.SMPC.LoadPersistentData(settings);
    saturn.Reset(true);
    return Sha256(sector);
}

static std::string JsonString(std::string_view text) {
    std::string out = "\"";
    for (unsigned char ch : text) {
        if (ch < 32 || ch >= 127 || ch == '"' || ch == '\\') {
            out += fmt::format("\\u{:04x}", ch);
        } else {
            out += ch;
        }
    }
    return out + '"';
}

static void Metadata(const Options &o, const ymir::Saturn &saturn, const std::string &headerHash, const Video &video,
                     const Simulation &sim) {
    const auto &header = saturn.GetCDInterface().GetDiscHeader();
    const bool pal = saturn.GetVideoStandard() == ymir::core::config::sys::VideoStandard::PAL;
    std::string exports = R"("meta","cpu","ram4k","frames")";
    if (o.draws)
        exports += R"(,"draws")";
    if (o.audio)
        exports += R"(,"audio")";
    if (o.deltas)
        exports += R"(,"ram_deltas")";
    if (o.pass)
        exports += R"(,"passes")";

    const auto snapshot = o.snapshot.empty() ? std::string{}
                                             : fmt::format(R"("snapshot_base_vblank":{},"ignore_ram_ranges":{},)",
                                                           o.qa_base_vblank, o.ignored);
    const auto meta = fmt::format(R"({{
  "schema":"phangrade.emu_export.v1","complete":true,"dropped_events":0,
  "console":"saturn_sh2","helper_name":"YmirHelpers","ymir_version":"{}",
  "cpu_backend":"interpreter","gpu_backend":"software","bios_xxh128":"{}",
  "media":{{"game_id":{},"title":{},"disc_header_sha256":"{}"}},
  "determinism":{{"rtc_seed":{},"threaded_rendering":false,"guest_clocked_audio":true}},
  {}"clocks":{{"vblank_hz":{},"audio_sample_rate_hz":44100}},
  "memory_regions":[{{"region_id":0,"name":"wram","guest_phys_base":"0x{:08x}",
    "size_bytes":{},"page_size_bytes":4096,"page_count":{},"ram_byte_order":"big",
    "unmapped_page_hash":0,"banks":[
      {{"name":"low","guest_phys_base":"0x{:08x}","size_bytes":{}}},
      {{"name":"high","guest_phys_base":"0x{:08x}","size_bytes":{}}}]}}],
  "exports_enabled":[{}],"vblanks_simulated":{},"vblanks_digested":[1,{}],
  "vblanks_captured":[{}],"audio_total_frames":{},"draw_count":{},"pass_dump_frame":{}
}}
)",
                                  Ymir_VERSION, ymir::ToString(saturn.GetIPLHash()), JsonString(header.productNumber),
                                  JsonString(header.gameTitle), headerHash, o.rtc, snapshot,
                                  pal ? ymir::sys::kPALFrameRate : ymir::sys::kNTSCFrameRate, Simulation::low,
                                  Simulation::pageCount * Simulation::pageSize, Simulation::pageCount, Simulation::low,
                                  Simulation::bankSize, Simulation::high, Simulation::bankSize, exports, o.frames,
                                  o.frames, fmt::join(video.captures, ","), sim.samples, video.totalDraws, o.pass);
    Save(o.root / "manifest.json", meta);
    Save(o.root / "meta.json.tmp", meta);
    fs::rename(o.root / "meta.json.tmp", o.root / "meta.json");
}

static void Run(Options options) {
    if (fs::exists(options.root) && !fs::is_empty(options.root)) {
        throw std::runtime_error("Output directory must be empty");
    }
    const auto start = std::chrono::steady_clock::now();
    const auto chunks = ReadSnapshot(options);
    PadSlice pads;
    auto saturn = std::make_unique<ymir::Saturn>();
    const auto hash = Load(*saturn, options);
    auto renderer = saturn->VDP.UseSoftwareRenderer();
    if (!renderer) {
        throw std::runtime_error("Software renderer initialization failed");
    }
    // Hardware-faithful scanout: weave interlace and a plain mesh, no host-side enhancements.
    saturn->VDP.SetEnhancements(ymir::vdp::config::Enhancements{});
    if (!options.discHash.empty() && options.discHash != hash)
        throw std::runtime_error("Snapshot disc header SHA-256 mismatch");
    pads.Load(*saturn, options, chunks);
    if (!chunks.empty()) {
        ApplySnapshot(*saturn, chunks, options);
        const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start);
        fmt::println("Snapshot paused at vblank {}, load {:.2f} ms", options.qa_base_vblank, elapsed.count());
    }
    fs::create_directories(options.root);
    Simulation sim(options);
    Video video(options, *renderer.Value());
    if (options.audio) {
        saturn->SCSP.SetSampleCallback(util::MakeClassMemberOptionalCallback<&Simulation::Sample>(&sim));
    }
    for (uint32 index = 0; index < options.frames; ++index) {
        pads.Step(index + 1);
        video.BeginFrame(index + 1);
        saturn->RunFrame();
        video.EndFrame();
        sim.EndFrame(*saturn, index + 1);
    }
    video.Finish();
    sim.Finish(options.root);
    SaveSnapshots(*saturn, options, hash);
    Metadata(options, *saturn, hash, video, sim);
    fmt::println("{} vblanks, {} draws, {} stereo samples, {} frames captured", options.frames, video.totalDraws,
                 sim.samples, video.captures.size());
}

} // namespace qa

int main(int argc, char **argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--help") {
            std::cout << qa::usage;
            return 0;
        }
        qa::Run(qa::Parse(argc, argv));
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "ymir-qa: " << e.what() << '\n';
        return 1;
    }
}
