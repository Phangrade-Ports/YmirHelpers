#include "bundle.hpp"

namespace qa {

static std::string Texture(const VDP1Memory &mem, uint32 address, uint32 width, uint32 height, uint32 format) {
    constexpr std::array formats{"bank4", "lut4", "bank6", "bank7", "bank8", "rgb555"};
    if (!width || !height || format >= formats.size()) {
        return "[]";
    }
    const auto bytes = width * height * (format == 5 ? 2 : 1) / (format < 2 ? 2 : 1);
    std::span<const uint8> data = std::span{mem.VRAM}.subspan(address);
    std::vector<uint8> wrapped;
    if (bytes > data.size()) {
        wrapped.assign(data.begin(), data.end());
        wrapped.insert(wrapped.end(), mem.VRAM.begin(), mem.VRAM.begin() + (bytes - data.size()));
        data = wrapped;
    }
    return fmt::format(R"([{{"slot":0,"guest_addr":"0x{:08x}","w":{},"h":{},"fmt":"{}","mips":1,)"
                       R"("wrap":["clamp","clamp"],"filter":"nearest","sha256":"{}"}}])",
                       0x05c00000 + address, width, height, formats[format], Sha256(data.first(bytes)));
}

void Video::Draw(const VDPState &state, uint32 address, std::span<const CoordS32> vertices) {
    // The renderer has already followed links, applied local coordinates and expanded zoomed sprites.
    auto word = [&](uint32 offset) { return state.mem1.ReadVRAM<uint16>(address + offset); };
    const uint16 control = word(0);
    const unsigned opcode = control & 15;
    constexpr std::array types{"sprite",   "scaled_sprite", "distorted_sprite", "distorted_sprite", "polygon",
                               "polyline", "line",          "polyline"};
    const VDP1Command::DrawMode mode{.u16 = word(4)};
    const VDP1Command::Size size{.u16 = word(10)};
    const bool textured = opcode <= 3;
    const uint32 tex = textured ? word(8) * 8u : 0;
    const uint32 width = textured ? size.H * 8u : 0;
    const uint32 height = textured ? size.V : 0;
    const auto &fb = state.regs1.tvmr;
    const auto &clip = state.state1;
    const auto prim = opcode == 6 ? "line_list" : opcode >= 5 ? "line_loop" : "quads";
    const std::array<uint16, 2> program{control, mode.u16};

    auto x0 = vertices[0].x(), x1 = x0, y0 = vertices[0].y(), y1 = y0;
    std::string coords;
    for (const auto &[x, y] : vertices) {
        x0 = std::min(x0, x);
        x1 = std::max(x1, x);
        y0 = std::min(y0, y);
        y1 = std::max(y1, y);
        coords += fmt::format("{}[{},{}]", coords.empty() ? "" : ",", x, y);
    }

    draws << fmt::format(R"({{"vblank":{},"n":{},"pass_id":0,"k":"draw","prim":"{}","vtx_count":{},)"
                         R"("target":{{"id":{},"w":{},"h":{},"fmt":"{}"}},"viewport":[0,0,{},{},0,1],)"
                         R"("scissor":[0,0,{},{}],"bbox_px":[{},{},{},{}],"coords":[{}],)",
                         frame, draw++, prim, vertices.size(), +state.fbIndex.draw, fb.fbSizeH, fb.fbSizeV,
                         fb.pixel8Bits ? "vdp1_8" : "vdp1_16", fb.fbSizeH, fb.fbSizeV, clip.sysClipH, clip.sysClipV, x0,
                         y0, x1, y1, coords);

    const auto src = mode.colorCalcBits == 1 ? "zero" : mode.colorCalcBits & 2 ? "half" : "one";
    draws << fmt::format(R"("blend":{{"enable":{},"src_rgb":"{}","dst_rgb":"{}","op_rgb":"add",)"
                         R"("src_a":"one","dst_a":"zero","op_a":"add","logic_op":"none","write_mask":7}},)"
                         R"("depth":{{"enable":false,"write":false,"func":"always","bias":0}},)"
                         R"("alpha_test":{{"enable":{},"func":"not_equal","ref":0}},"cull":"none","nan_inf":0,)"
                         R"("prog_hash":"{:016x}","textures":{},)",
                         mode.colorCalcBits != 0, src, mode.colorCalcBits & 1 ? "half" : "zero",
                         textured && !mode.transparentPixelDisable, Digest(program.data(), sizeof(program)),
                         Texture(state.mem1, tex, width, height, mode.colorMode));

    draws << fmt::format(
                 R"("cmd_index":{},"cmd_addr":{},"type":"{}","color":{},"blend_mode":{},"gouraud":{},"mesh":{},)"
                 R"("texture_addr":{},"texture_width":{},"texture_height":{},"vdp2_layers_mask":{},)"
                 R"("ext":{{"cmdctrl":{},"cmdpmod":{},"gouraud_addr":{},"user_clip":[{},{},{},{}]}}}})",
                 address / 32, address, types.at(opcode), word(6), +mode.colorCalcBits, bool(mode.gouraudEnable),
                 bool(mode.meshEnable), tex, width, height, state.regs2.ReadBGON() & 0x3f, control, mode.u16,
                 word(28) * 8u, clip.userClipX0, clip.userClipY0, clip.userClipX1, clip.userClipY1)
          << '\n';
    ++totalDraws;
}

} // namespace qa
