#include "bundle.hpp"

#include <cstring>

namespace qa {

// phangrade.emu_export.v1 hashes little-endian words of the unmodified guest byte image.
uint64 Digest(const void *data, size_t bytes) {
    auto p = static_cast<const uint8 *>(data);
    uint64 hash = 1469598103934665603ULL;
    constexpr uint64 prime = 1099511628211ULL;
    while (bytes >= 8) {
        uint64 word;
        std::memcpy(&word, p, 8);
        hash = (hash ^ word) * prime;
        p += 8;
        bytes -= 8;
    }
    while (bytes--) {
        hash = (hash ^ *p++) * prime;
    }
    return hash;
}

static uint64 CpuDigest(const ymir::Saturn &saturn) {
    std::vector<uint32> words{saturn.slaveSH2Enabled};
    for (auto cpu : {&saturn.masterSH2, &saturn.slaveSH2}) {
        const auto &p = cpu->GetProbe();
        words.insert(words.end(), p.R().begin(), p.R().end());
        words.insert(words.end(), {p.PC(), p.PR(), p.SR().u32, p.GBR(), p.VBR(), p.MAC().H, p.MAC().L});
    }
    return Digest(words.data(), words.size() * sizeof(uint32));
}

template <class T>
static void Write(std::ofstream &file, T value) {
    static_assert(std::is_unsigned_v<T>);
    file.write(reinterpret_cast<const char *>(&value), sizeof(value));
}

Simulation::Simulation(const Options &options)
    : digests(Output(options.root / "vblank_digests.jsonl"))
    , pages(Output(options.root / "ram4k_pages.bin"))
    , options(options) {
    pages << "PRAM4K01";
    Write(pages, 1u); // version
    Write(pages, 1u); // regions
    if (options.deltas) {
        deltas = Output(options.root / "ram_deltas.jsonl");
    }
    if (options.audio) {
        wav = Output(options.root / "audio.wav");
        pcm = Output(options.root / "audio.pcm");
        wav.write(std::array<char, 44>{}.data(), 44);
    }
}

void Simulation::Sample(sint16 left, sint16 right) {
    audio.push_back(left);
    audio.push_back(right);
}

void Simulation::EndFrame(const ymir::Saturn &saturn, uint32 frame) {
    std::vector<uint32> dirty;
    uint64 fold = 0;
    auto bank = [&](uint32 base, std::span<const uint8, bankSize> memory) {
        for (uint32 offset = 0; offset < bankSize; offset += pageSize) {
            const uint32 index = (base - low + offset) / pageSize;
            auto page = memory.subspan(offset, pageSize);
            std::array<uint8, pageSize> masked;
            const uint32 address = base + offset;
            for (auto [first, last] : options.ranges) {
                if (last < address || first >= address + pageSize)
                    continue;
                if (page.data() != masked.data()) {
                    std::copy(page.begin(), page.end(), masked.begin());
                    page = masked;
                }
                std::fill(masked.begin() + (std::max(first, address) - address),
                          masked.begin() + (std::min(last, address + pageSize - 1) - address + 1), 0);
            }
            const auto hash = Digest(page.data(), pageSize);
            fold ^= std::rotl(hash, index & 63);
            if (frame == 1 || hashes[index] != hash) {
                dirty.push_back(index);
                hashes[index] = hash;
                if (deltas.is_open()) {
                    deltas
                        << fmt::format(
                               R"({{"vblank":{},"region_id":0,"page_index":{},"address":"0x{:08x}","page_fnv1a64":"0x{:016x}"}})",
                               frame, index, base + offset, hash)
                        << '\n';
                }
            }
        }
    };
    bank(low, saturn.mem.WRAMLow);
    bank(high, saturn.mem.WRAMHigh);

    const std::streamoff start = pages.tellp();
    Write(pages, frame);
    Write(pages, uint16{0});
    Write(pages, static_cast<uint16>(frame != 1));
    Write(pages, frame == 1 ? pageCount : static_cast<uint32>(dirty.size()));
    Write(pages, 0u);
    if (frame == 1) {
        pages.write(reinterpret_cast<const char *>(hashes.data()), pageCount * sizeof(uint64));
    } else {
        for (auto index : dirty) {
            Write(pages, index);
            Write(pages, hashes[index]);
        }
    }
    const std::streamoff end = pages.tellp();
    digests << fmt::format(R"({{"vblank":{},"pc":"0x{:08x}","cpu_digest":"0x{:016x}","ram4k":{{"region_id":0,)"
                           R"("bin_offset":{},"bin_bytes":{},"dirty_pages":{},"xor_fold_digest":"0x{:016x}"}})",
                           frame, saturn.masterSH2.GetProbe().PC(), CpuDigest(saturn), start, end - start, dirty.size(),
                           fold);

    if (wav.is_open()) {
        const size_t bytes = audio.size() * sizeof(sint16);
        samples += audio.size() / 2;
        if (samples > (UINT32_MAX - 36) / 4) {
            throw std::runtime_error("Audio exceeds RIFF size limit");
        }
        for (auto out : {&pcm, &wav}) {
            out->write(reinterpret_cast<const char *>(audio.data()), bytes);
        }
        digests << fmt::format(R"(,"audio":{{"samples_this_vblank":{},"samples_total":{},"pcm_fnv1a64":"0x{:016x}"}})",
                               audio.size() / 2, samples, Digest(audio.data(), bytes));
        audio.clear();
    }
    digests << "}\n";
}

void Simulation::Finish(const fs::path &root) {
    digests.close();
    pages.close();
    if (deltas.is_open()) {
        deltas.close();
    }
    if (!wav.is_open()) {
        return;
    }
    pcm.close();
    const uint32 bytes = static_cast<uint32>(samples * 4);
    wav.seekp(0);
    wav << "RIFF";
    Write(wav, 36u + bytes);
    wav << "WAVEfmt ";
    Write(wav, 16u);
    Write(wav, uint16{1});
    Write(wav, uint16{2});
    Write(wav, 44100u);
    Write(wav, 44100u * 4);
    Write(wav, uint16{4});
    Write(wav, uint16{16});
    wav << "data";
    Write(wav, bytes);
    wav.close();
    Save(root / "audio.json",
         fmt::format(R"({{"source":"SCSP","format":"s16le","channels":2,"sample_rate_hz":44100,"frames":{}}})",
                     samples));
}

} // namespace qa
