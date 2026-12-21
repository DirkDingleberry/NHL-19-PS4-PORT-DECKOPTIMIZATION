// SPDX-License-Identifier: GPL-2.0-or-later
// deck: BB_FUSE_MAD (shader_recompiler/recompiler.h). A hand-written GCN pixel shader with one
// v_mad_f32 (v4 = FragCoord.x * FragCoord.y + FragCoord.z, exported to MRT0) goes through the
// translator. Without the switch it must be a multiply and an add; with BB_FUSE_MAD=1 one fused
// multiply-add. Writes fuse-mad.spv for spirv-val.
#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/recompiler.h"
#include "shader_recompiler/runtime_info.h"

int main(int argc, char** argv) {
    using namespace Shader;
    const std::filesystem::path dir = argc > 1 ? argv[1] : ".";
    std::filesystem::create_directories(dir);
    // GCN2 (PS4) encodings.
    static const std::array<u32, 8> code{
        0xBEEB03FF, 0x00000000, // s_mov_b32 vcc_hi, #0 (the token compiled shaders start with)
        0xD2820004, 0x040A0300, // v_mad_f32 v4, v0, v1, v2 (VOP3, opcode 321)
        0xF800180F, 0x04040404, // exp mrt0 v4, v4, v4, v4 done vm
        0xBF810000,             // s_endpgm
        0xBF810000,
    };
    static const std::array<u32, ShaderParams::NumShaderUserData> user_data{};
    const ShaderParams params{.user_data = user_data, .code = code, .hash = 0xF05EAD};
    Info info{HwStage::Fragment, SwStage::Fragment, params};
    RuntimeInfo runtime{};
    runtime.Initialize(info.hw_stage, info.sw_stage);
    // v0..v2 hold FragCoord.x, .y, .z.
    runtime.hw.fs.addr_flags.pos_x_float_ena = 1;
    runtime.hw.fs.addr_flags.pos_y_float_ena = 1;
    runtime.hw.fs.addr_flags.pos_z_float_ena = 1;
    runtime.hw.fs.en_flags = runtime.hw.fs.addr_flags;
    runtime.hw.fs.color_buffers[0].num_format = AmdGpu::NumberFormat::Float;
    runtime.hw.fs.color_buffers[0].export_format = AmdGpu::ShaderExportFormat::ABGR_32;
    Profile profile{};
    profile.supported_spirv = 0x00010600;
    profile.support_int64 = true;
    profile.support_float64 = true;
    Pools pools;
    const IR::Program program = TranslateProgram(code, pools, info, runtime, profile);
    u32 fma = 0, mul = 0, add = 0;
    for (const IR::Block* block : program.blocks) {
        for (const IR::Inst& inst : block->Instructions()) {
            fma += inst.GetOpcode() == IR::Opcode::FPFma32;
            mul += inst.GetOpcode() == IR::Opcode::FPMul32;
            add += inst.GetOpcode() == IR::Opcode::FPAdd32;
        }
    }
    Backend::Bindings bindings{};
    const auto spv = Backend::SPIRV::EmitSPIRV(profile, runtime, program, bindings);
    std::ofstream out(dir / "fuse-mad.spv", std::ios::binary);
    out.write(reinterpret_cast<const char*>(spv.data()), spv.size() * sizeof(u32));
    if (!out) return 1;
    const bool fused = FuseMadEnabled();
    std::printf("fuse-mad-test: BB_FUSE_MAD %s: %u fused, %u multiplies, %u adds, %zu SPIR-V words\n",
                fused ? "on" : "off", fma, mul, add, spv.size());
    return fused ? (fma == 1 && mul == 0 && add == 0 ? 0 : 1)
                 : (fma == 0 && mul == 1 && add == 1 ? 0 : 1);
}
