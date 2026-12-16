#include "bundle.hpp"

#include <stb_image_write.h>

namespace qa {

static void Png(const fs::path &path, std::span<const uint32> pixels, uint32 width, uint32 height, uint32 stride) {
    auto file = Output(path);
    // Keep exceptions inside the C callback boundary until stb has released its buffers.
    file.exceptions(std::ios::goodbit);
    auto write = [](void *context, void *data, int bytes) {
        static_cast<std::ofstream *>(context)->write(static_cast<char *>(data), bytes);
    };
    const bool encoded = stbi_write_png_to_func(write, &file, width, height, 4, pixels.data(), stride * 4);
    file.close();
    if (!encoded || !file) {
        throw std::runtime_error("Could not write PNG");
    }
}

Video::Video(const Options &options, SoftwareVDPRenderer &renderer)
    : options(options)
    , callbacks(renderer.SwCallbacks) {
    fs::create_directories(options.root / "frames");
    if (options.draws) {
        draws = Output(options.root / "draws.jsonl");
        callbacks.Draw = util::MakeClassMemberOptionalCallback<&Video::Draw>(this);
    }
    callbacks.FrameComplete = util::MakeClassMemberOptionalCallback<&Video::FrameComplete>(this);
}

void Video::BeginFrame(uint32 number) {
    frame = number;
    draw = 0;
    received = false;
    capture = frame == options.frames || frame == options.pass || (options.interval && frame % options.interval == 0);
    // In interlaced modes Ymir retains the opposite field from the preceding vblank.
    if (options.pass && frame == std::max(1u, options.pass - 1)) {
        callbacks.BeginLine = util::MakeClassMemberOptionalCallback<&Video::BeginLine>(this);
        callbacks.LayerLine = util::MakeClassMemberOptionalCallback<&Video::LayerLine>(this);
    }
}

void Video::BeginLine(uint32 y, uint32 width, uint32 height) {
    if (y >= kMaxResV || width > kMaxResH) {
        throw std::runtime_error("Invalid scanline dimensions");
    }
    for (auto &layer : layers) {
        if (width != layerWidth || height != layerHeight) {
            layer.assign(kMaxResH * kMaxResV, 0);
        }
        std::fill_n(layer.data() + y * kMaxResH, width, 0);
    }
    layerWidth = width;
    layerHeight = height;
}

void Video::LayerLine(uint32 layer, uint32 y, std::span<const Color888> colors, std::span<const uint8> priorities,
                      std::span<const SpriteData::Special> special) {
    auto row = layers.at(layer).data() + y * kMaxResH;
    for (size_t x = 0; x < colors.size(); ++x) {
        if (priorities[x] && (special.empty() || special[x] == SpriteData::Special::Normal)) {
            row[x] = colors[x].u32 | 0xff000000u;
        }
    }
}

void Video::FrameComplete(uint32 *pixels, uint32 width, uint32 height) {
    if (!capture) {
        return;
    }
    if (received || !width || !height || width > kMaxResH || height > kMaxResV) {
        throw std::runtime_error("Unexpected software framebuffer");
    }
    received = true;
    std::span<const uint32> composite{pixels, width * height};
    Png(options.root / "frames" / fmt::format("frame_{:06}.png", frame), composite, width, height, width);
    captures.push_back(frame);
    if (frame == options.pass) {
        Passes(composite, width, height);
    }
}

void Video::Passes(std::span<const uint32> composite, uint32 width, uint32 height) {
    const auto dir = options.root / "passes" / fmt::format("frame_{:06}", frame);
    fs::create_directories(dir);
    auto report = Output(dir / "passes.json");
    report << fmt::format(R"({{"vblank":{},"width":{},"height":{},"passes":[)", frame, width, height);
    // VDP2's priority stack indexes sprite, RBG0, NBG0/RBG1, NBG1, NBG2, NBG3.
    constexpr std::array order{0, 2, 3, 4, 5, 1};
    constexpr std::array names{"VDP1", "NBG0", "NBG1", "NBG2", "NBG3", "RBG0", "composite"};
    for (size_t id = 0; id < names.size(); ++id) {
        const bool final = id == order.size();
        const auto pixels = final ? composite : std::span<const uint32>{layers[order[id]]};
        const auto stride = final ? width : kMaxResH;
        uint32 changed = 0;
        for (uint32 y = 0; y < height; ++y) {
            for (auto pixel : pixels.subspan(y * stride, width)) {
                changed += final ? (pixel & 0xffffff) != 0 : pixel != 0;
            }
        }
        const auto name = fmt::format("pass_{:02}.png", id);
        Png(dir / name, pixels, width, height, stride);
        report << (id ? ",\n" : "\n")
               << fmt::format(R"({{"pass_id":{},"name":"{}","png":"{}","baseline":"{}","changed_pixels":{}}})", id,
                              names[id], name, final ? "black" : "transparent", changed);
    }
    report << "\n]}\n";
    report.close();
}

void Video::EndFrame() {
    if (capture && !received) {
        throw std::runtime_error("Missing software framebuffer");
    }
    if (frame == options.pass) {
        callbacks.BeginLine = {};
        callbacks.LayerLine = {};
    }
    if (options.draws) {
        draws << fmt::format(R"({{"vblank":{},"n":{},"pass_id":6,"k":"present"}})", frame, draw) << '\n';
    }
}

void Video::Finish() {
    if (options.draws) {
        draws.close();
    }
}

} // namespace qa
