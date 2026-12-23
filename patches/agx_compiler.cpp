// Apple AGX G10P (T8015) shader compiler backend for hakios-metal:
// Apple AIR -> NIR (libair.a) -> Apple AGX ISA (Mesa 25.0.7 libasahi_compiler.a).
#include "hakios-metal/compiler.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "nir.h"
#include "nir_builder.h"
#include "nir_air.h"
#include "asahi/compiler/agx_compile.h"
#include "util/ralloc.h"

extern "C" void agx_preprocess_nir(nir_shader *nir, const nir_shader *libagx);

namespace hakios::metal {

namespace {

thread_local std::vector<LinkedFunction> tLinked;
thread_local const KernelStageInput* tStageIn = nullptr;

bool refuse(std::string* why, const std::string& msg) {
    if (why) *why = msg;
    return false;
}

Resource::Kind mapKind(enum air_resource_kind k) {
    switch (k) {
    case AIR_RESOURCE_CONSTANT_BUFFER:    return Resource::kConstantBuffer;
    case AIR_RESOURCE_DEVICE_BUFFER:      return Resource::kDeviceBuffer;
    case AIR_RESOURCE_THREADGROUP_BUFFER: return Resource::kThreadgroupBuffer;
    case AIR_RESOURCE_TEXTURE:            return Resource::kTexture;
    case AIR_RESOURCE_IMAGE:              return Resource::kImage;
    case AIR_RESOURCE_SAMPLER:            return Resource::kSampler;
    }
    return Resource::kDeviceBuffer;
}

std::vector<Resource> copyResources(const struct air_shader_info& info) {
    std::vector<Resource> out;
    out.reserve(info.num_resources);
    for (unsigned i = 0; i < info.num_resources; i++) {
        const air_resource& r = info.resources[i];
        Resource res{};
        res.kind = mapKind(r.kind);
        res.index = r.index;
        res.sizeBytes = r.size;
        res.read = r.read;
        res.write = r.write;
        res.irWrite = r.ir_write;
        res.nullTexture = r.null_texture;
        res.inlineSampler = r.inline_sampler;
        if (r.type_name) res.typeName = r.type_name;
        res.argbufSet = r.argbuf_set;
        res.argbufOffset = r.argbuf_whole ? kArgbufWhole : r.argbuf_offset;
        out.push_back(std::move(res));
    }
    return out;
}

std::vector<air_constant_value> buildConstants(const FunctionConstants& constants) {
    std::vector<air_constant_value> out;
    out.reserve(constants.size());
    for (const auto& c : constants) {
        air_constant_value v{};
        v.index = c.index;
        v.bits = c.bits;
        memcpy(v.more, c.more, sizeof(v.more));
        out.push_back(v);
    }
    return out;
}

}  // namespace

LinkedScope::LinkedScope(std::vector<LinkedFunction> functions) : saved_(std::move(tLinked)) { tLinked = std::move(functions); }
LinkedScope::~LinkedScope() { tLinked = std::move(saved_); }
StageInScope::StageInScope(const KernelStageInput* input) : saved_(tStageIn) { tStageIn = input; }
StageInScope::~StageInScope() { tStageIn = saved_; }

bool hasCompiler() { return true; }
const char* compilerBuild() { return "agx-g10p-mesa25"; }
unsigned stageCachePrune() { return 0; }
std::string stageCacheFileName(const void*, size_t, const FunctionConstants&, uint32_t, const KnownBuffer*, uint32_t) { return {}; }
std::unique_ptr<CompiledStage> compileStageCached(const void*, size_t, const FunctionConstants&, uint32_t, const KnownBuffer*, uint32_t) { return nullptr; }

bool knownBufferControlBytes(const void*, size_t, const FunctionConstants&, uint32_t, size_t length, std::vector<uint8_t>* mask, std::string*) {
    if (mask) mask->assign(length, 0);
    return true;
}

bool guessStageInput(const void* bitcode, size_t size, uint32_t firstBuffer, KernelStageInput* out) {
    static const struct { const char* name; uint32_t format, bytes; } kTypes[] = {
        {"float", 28, 4}, {"float2", 29, 8}, {"float3", 30, 12}, {"float4", 31, 16},
        {"half", 53, 2}, {"half2", 25, 4}, {"half3", 26, 6}, {"half4", 27, 8},
        {"int", 32, 4}, {"int2", 33, 8}, {"int3", 34, 12}, {"int4", 35, 16},
        {"uint", 36, 4}, {"uint2", 37, 8}, {"uint3", 38, 12}, {"uint4", 39, 16},
        {"uchar4", 3, 4}, {"char4", 6, 4}, {"ushort2", 13, 4}, {"ushort4", 15, 8},
        {"short2", 16, 4}, {"short4", 18, 8}, {"uchar", 45, 1}, {"ushort", 49, 2},
    };
    void* mem = ralloc_context(nullptr);
    unsigned locations[31];
    const char* types[31];
    const int n = air_module_stage_in(mem, bitcode, size, locations, types, 31);
    out->attributes.clear();
    out->layouts.clear();
    for (int i = 0; i < n && i < 31; i++) {
        const char* t = types[i];
        if (std::strncmp(t, "packed_", 7) == 0) t += 7;
        uint32_t format = 31, bytes = 16;
        for (const auto& k : kTypes)
            if (std::strcmp(k.name, t) == 0) format = k.format, bytes = k.bytes;
        const uint32_t buffer = firstBuffer - uint32_t(i);
        out->attributes.push_back(KernelStageInput::Attribute{locations[i], format, 0, buffer});
        out->layouts.push_back(KernelStageInput::Layout{buffer, bytes, 5, 1});
    }
    ralloc_free(mem);
    return n > 0;
}

static bool lowerAgxBufferIntr(nir_builder* b, nir_intrinsic_instr* intr, void*) {
    b->cursor = nir_before_instr(&intr->instr);
    switch (intr->intrinsic) {
    case nir_intrinsic_load_ubo: {
        unsigned idx = nir_src_is_const(intr->src[0]) ? nir_src_as_uint(intr->src[0]) : 0;
        nir_def* base = nir_load_preamble(b, 1, 64, .base = static_cast<int>(idx * 4u));
        nir_def* off = nir_u2u64(b, intr->src[1].ssa);
        nir_def* addr = nir_iadd(b, base, off);
        nir_def* val = nir_load_global_constant(b, addr, nir_intrinsic_align(intr),
                                                intr->def.num_components, intr->def.bit_size);
        nir_def_rewrite_uses(&intr->def, val);
        nir_instr_remove(&intr->instr);
        return true;
    }
    case nir_intrinsic_load_ssbo: {
        unsigned idx = nir_src_is_const(intr->src[0]) ? nir_src_as_uint(intr->src[0]) : 0;
        nir_def* base = nir_load_preamble(b, 1, 64, .base = static_cast<int>(idx * 4u));
        nir_def* off = nir_u2u64(b, intr->src[1].ssa);
        nir_def* addr = nir_iadd(b, base, off);
        nir_def* val = nir_load_global(b, addr, nir_intrinsic_align(intr),
                                       intr->def.num_components, intr->def.bit_size);
        nir_def_rewrite_uses(&intr->def, val);
        nir_instr_remove(&intr->instr);
        return true;
    }
    case nir_intrinsic_store_ssbo: {
        unsigned idx = nir_src_is_const(intr->src[1]) ? nir_src_as_uint(intr->src[1]) : 0;
        nir_def* base = nir_load_preamble(b, 1, 64, .base = static_cast<int>(idx * 4u));
        nir_def* off = nir_u2u64(b, intr->src[2].ssa);
        nir_def* addr = nir_iadd(b, base, off);
        nir_store_global(b, addr, nir_intrinsic_align(intr), intr->src[0].ssa, nir_intrinsic_write_mask(intr));
        nir_instr_remove(&intr->instr);
        return true;
    }
    case nir_intrinsic_ssbo_atomic: {
        unsigned idx = nir_src_is_const(intr->src[0]) ? nir_src_as_uint(intr->src[0]) : 0;
        nir_def* base = nir_load_preamble(b, 1, 64, .base = static_cast<int>(idx * 4u));
        nir_def* off = nir_u2u64(b, intr->src[1].ssa);
        nir_def* addr = nir_iadd(b, base, off);
        nir_def* val = nir_global_atomic(b, intr->def.bit_size, addr, intr->src[2].ssa,
                                         .atomic_op = nir_intrinsic_atomic_op(intr));
        nir_def_rewrite_uses(&intr->def, val);
        nir_instr_remove(&intr->instr);
        return true;
    }
    case nir_intrinsic_load_input: {
        nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
        if (b->shader->info.stage == MESA_SHADER_FRAGMENT) {
            nir_def* bary = nir_load_barycentric_pixel(b, 32, .interp_mode = INTERP_MODE_FLAT);
            nir_def* v = nir_load_interpolated_input(b, intr->def.num_components, intr->def.bit_size,
                                                     bary, intr->src[0].ssa,
                                                     .base = nir_intrinsic_base(intr),
                                                     .component = nir_intrinsic_component(intr),
                                                     .io_semantics = sem);
            nir_def_rewrite_uses(&intr->def, v);
            nir_instr_remove(&intr->instr);
            return true;
        } else if (b->shader->info.stage == MESA_SHADER_VERTEX) {
            nir_def* v = nir_load_preamble(b, intr->def.num_components, intr->def.bit_size,
                                           .base = static_cast<int>(nir_intrinsic_base(intr) * 8));
            nir_def_rewrite_uses(&intr->def, v);
            nir_instr_remove(&intr->instr);
            return true;
        }
        return false;
    }
    case nir_intrinsic_load_base_instance:
    case nir_intrinsic_load_base_vertex:
    case nir_intrinsic_load_first_vertex:
    case nir_intrinsic_load_draw_id: {
        nir_def_rewrite_uses(&intr->def, nir_imm_intN_t(b, 0, intr->def.bit_size));
        nir_instr_remove(&intr->instr);
        return true;
    }
    case nir_intrinsic_load_num_workgroups: {
        nir_def* v = nir_load_preamble(b, intr->def.num_components, intr->def.bit_size, .base = 128u);
        nir_def_rewrite_uses(&intr->def, v);
        nir_instr_remove(&intr->instr);
        return true;
    }
    case nir_intrinsic_load_shared:
    case nir_intrinsic_store_shared: {
        unsigned offIdx = (intr->intrinsic == nir_intrinsic_store_shared) ? 1u : 0u;
        if (intr->src[offIdx].ssa->bit_size != 32) {
            nir_src_rewrite(&intr->src[offIdx], nir_u2u32(b, intr->src[offIdx].ssa));
            return true;
        }
        return false;
    }
    case nir_intrinsic_demote: {
        nir_sample_mask_agx(b, nir_imm_intN_t(b, 0xffff, 16), nir_imm_intN_t(b, 0, 16));
        nir_instr_remove(&intr->instr);
        return true;
    }
    case nir_intrinsic_demote_if: {
        nir_def* mask = nir_bcsel(b, intr->src[0].ssa, nir_imm_intN_t(b, 0xffff, 16), nir_imm_intN_t(b, 0, 16));
        nir_sample_mask_agx(b, mask, nir_imm_intN_t(b, 0, 16));
        nir_instr_remove(&intr->instr);
        return true;
    }
    case nir_intrinsic_load_output: {
        if (b->shader->info.stage == MESA_SHADER_FRAGMENT) {
            nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
            unsigned rt = (sem.location >= FRAG_RESULT_DATA0) ? (sem.location - FRAG_RESULT_DATA0) : 0u;
            nir_def* v = nir_load_local_pixel_agx(b, intr->def.num_components, 16,
                                                  nir_imm_intN_t(b, 0xffff, 16),
                                                  .base = static_cast<int>(rt * 8u),
                                                  .format = PIPE_FORMAT_R16_FLOAT);
            if (intr->def.bit_size == 32) v = nir_f2f32(b, v);
            nir_def_rewrite_uses(&intr->def, v);
            nir_instr_remove(&intr->instr);
            return true;
        }
        return false;
    }
    case nir_intrinsic_load_frag_coord: {
        nir_def* pc = nir_u2u32(b, nir_load_pixel_coord(b));
        nir_def* x = nir_fadd_imm(b, nir_u2f32(b, nir_channel(b, pc, 0)), 0.5);
        nir_def* y = nir_fadd_imm(b, nir_u2f32(b, nir_channel(b, pc, 1)), 0.5);
        nir_def* z = nir_load_frag_coord_zw(b, .component = 2);
        nir_def* w = nir_load_frag_coord_zw(b, .component = 3);
        nir_def* v = nir_vec4(b, x, y, z, w);
        if (intr->def.bit_size == 16) v = nir_f2f16(b, v);
        nir_def_rewrite_uses(&intr->def, v);
        nir_instr_remove(&intr->instr);
        return true;
    }
    case nir_intrinsic_load_point_coord: {
        nir_def* v = nir_imm_vec2(b, 0.5f, 0.5f);
        if (intr->def.bit_size == 16) v = nir_f2f16(b, v);
        nir_def_rewrite_uses(&intr->def, v);
        nir_instr_remove(&intr->instr);
        return true;
    }
    case nir_intrinsic_store_output: {
        nir_io_semantics sem = nir_intrinsic_io_semantics(intr);
        nir_def* val = intr->src[0].ssa;
        if (b->shader->info.stage == MESA_SHADER_VERTEX) {
            unsigned slot = (sem.location == VARYING_SLOT_POS) ? 0u :
                            (4u + (sem.location >= VARYING_SLOT_VAR0 ? (sem.location - VARYING_SLOT_VAR0) * 4u : 0u));
            unsigned comp = nir_intrinsic_component(intr);
            nir_def* idx = nir_imm_intN_t(b, slot + comp, 16);
            if (val->bit_size == 16) val = nir_f2f32(b, val);
            nir_store_uvs_agx(b, val, idx);
            nir_instr_remove(&intr->instr);
            return true;
        } else if (b->shader->info.stage == MESA_SHADER_FRAGMENT) {
            if (val->bit_size == 32 && val->num_components <= 4) {
                val = nir_f2f16(b, val);
            }
            unsigned rt = (sem.location >= FRAG_RESULT_DATA0) ? (sem.location - FRAG_RESULT_DATA0) : 0u;
            nir_store_local_pixel_agx(b, val, nir_imm_intN_t(b, 0xffff, 16), nir_undef(b, 2, 16),
                                      .base = static_cast<int>(rt * 8u), .write_mask = nir_intrinsic_write_mask(intr),
                                      .format = PIPE_FORMAT_R16_FLOAT);
            nir_instr_remove(&intr->instr);
            return true;
        }
        return false;
    }
    default:
        return false;
    }
}

static bool widenAgxTexCoords32(nir_builder* b, nir_instr* instr, void*) {
    if (instr->type != nir_instr_type_tex) return false;
    nir_tex_instr* tex = nir_instr_as_tex(instr);
    b->cursor = nir_before_instr(instr);
    if (tex->op == nir_texop_txs || tex->op == nir_texop_query_levels || tex->op == nir_texop_texture_samples) {
        nir_def* v = nir_imm_intN_t(b, 1, tex->def.bit_size);
        if (tex->def.num_components > 1) {
            nir_def* comps[4] = { v, v, v, v };
            v = nir_vec(b, comps, tex->def.num_components);
        }
        nir_def_rewrite_uses(&tex->def, v);
        nir_instr_remove(instr);
        return true;
    }
    bool progress = false;
    if (tex->op == nir_texop_txf_ms) {
        tex->op = nir_texop_txf;
        progress = true;
    }
    for (int i = int(tex->num_srcs) - 1; i >= 0; i--) {
        nir_tex_src_type st = tex->src[i].src_type;
        if (st == nir_tex_src_coord || st == nir_tex_src_backend1) {
            if (tex->src[i].src.ssa->bit_size != 32) {
                bool isFloat = (tex->op != nir_texop_txf && tex->op != nir_texop_txf_ms);
                nir_def* w = isFloat ? nir_f2f32(b, tex->src[i].src.ssa) : nir_u2u32(b, tex->src[i].src.ssa);
                nir_src_rewrite(&tex->src[i].src, w);
                progress = true;
            }
            if (st == nir_tex_src_coord) {
                tex->src[i].src_type = nir_tex_src_backend1;
                progress = true;
            }
        } else if (st == nir_tex_src_lod || st == nir_tex_src_bias || st == nir_tex_src_min_lod ||
                   st == nir_tex_src_ddx || st == nir_tex_src_ddy ||
                   st == nir_tex_src_backend2 ||
                   st == nir_tex_src_texture_offset || st == nir_tex_src_sampler_offset ||
                   st == nir_tex_src_texture_handle || st == nir_tex_src_sampler_handle) {
            /* Supported directly by agx_emit_tex */
        } else {
            nir_tex_instr_remove_src(tex, unsigned(i));
            progress = true;
        }
    }
    return progress;
}

static void logNirIntrinsics(nir_shader* nir, const char* tag) {
    nir_function_impl* impl = nir_shader_get_entrypoint(nir);
    if (!impl) return;
    fprintf(stderr, "agx_compiler[%s]: intrinsics:", tag);
    uint64_t seen[16] = {};
    unsigned nDeref = 0, nCall = 0, nTex = 0;
    nir_foreach_block(block, impl) {
        nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_deref) nDeref++;
            else if (instr->type == nir_instr_type_call) nCall++;
            else if (instr->type == nir_instr_type_tex) nTex++;
            else if (instr->type == nir_instr_type_intrinsic) {
                unsigned op = nir_instr_as_intrinsic(instr)->intrinsic;
                if (op < 1024 && !(seen[op / 64] & (1ULL << (op % 64)))) {
                    seen[op / 64] |= (1ULL << (op % 64));
                    fprintf(stderr, " %s", nir_intrinsic_infos[op].name);
                }
            }
        }
    }
    fprintf(stderr, " (deref=%u call=%u tex=%u)\n", nDeref, nCall, nTex);
    fflush(stderr);
}

static int agxTypeSizeVec4(const struct glsl_type* type, bool bindless) {
    (void)bindless;
    return glsl_count_attribute_slots(type, false);
}

static void prepareAgxNir(nir_shader* nir) {
    static bool glslInited = false;
    if (!glslInited) {
        glsl_type_singleton_init_or_ref();
        glslInited = true;
    }
    nir_inline_functions(nir);
    nir_remove_non_entrypoints(nir);
    nir_lower_system_values(nir);
    if (nir->info.stage == MESA_SHADER_COMPUTE) {
        nir_lower_compute_system_values(nir, nullptr);
    } else if (nir->info.stage == MESA_SHADER_VERTEX || nir->info.stage == MESA_SHADER_FRAGMENT) {
        nir_assign_io_var_locations(nir, nir_var_shader_in, &nir->num_inputs, nir->info.stage);
        nir_assign_io_var_locations(nir, nir_var_shader_out, &nir->num_outputs, nir->info.stage);
        nir_lower_io(nir, nir_var_shader_in | nir_var_shader_out, agxTypeSizeVec4,
                     (nir_lower_io_options)(nir_lower_io_lower_64bit_to_32 |
                                            nir_lower_io_use_interpolated_input_intrinsics));
        if (nir->info.stage == MESA_SHADER_VERTEX) {
            nir_lower_io_to_scalar(nir, nir_var_shader_out, nullptr, nullptr);
        }
    }
    nir_shader_intrinsics_pass(nir, lowerAgxBufferIntr, nir_metadata_control_flow, nullptr);
    nir_shader_instructions_pass(nir, widenAgxTexCoords32, nir_metadata_control_flow, nullptr);
    nir_lower_scratch_to_var(nir);
    nir_lower_indirect_derefs(nir, nir_var_function_temp, ~0u);
    nir_lower_vars_to_ssa(nir);
    nir_opt_dce(nir);
    nir_remove_dead_derefs(nir);
    agx_preprocess_nir(nir, nullptr);
    nir_shader_instructions_pass(nir, widenAgxTexCoords32, nir_metadata_control_flow, nullptr);
    nir_lower_indirect_derefs(nir, nir_var_function_temp, ~0u);
    nir_lower_vars_to_ssa(nir);
    nir_opt_dce(nir);
    nir_remove_dead_derefs(nir);
    logNirIntrinsics(nir, nir->info.name ? nir->info.name : "shader");
}

std::unique_ptr<CompiledKernel> compileAir(const void* bitcode, size_t size, std::string* why, const FunctionConstants& constants) {
    void* mem = ralloc_context(nullptr);
    auto fcs = buildConstants(constants);
    air_to_nir_options aopts{};
    aopts.constants = fcs.empty() ? nullptr : fcs.data();
    aopts.num_constants = unsigned(fcs.size());
    aopts.library_wrapper = true;
    air_shader_info ainfo{};
    const char* err = nullptr;
    nir_shader* nir = air_to_nir(mem, bitcode, size, nullptr, &aopts, &agx_nir_options, &ainfo, &err);
    if (!nir) {
        refuse(why, std::string("AGX air_to_nir failed: ") + (err ? err : "unknown"));
        ralloc_free(mem);
        return nullptr;
    }
    if (nir->info.stage != MESA_SHADER_COMPUTE) {
        refuse(why, "AGX compileAir: not a compute kernel");
        ralloc_free(mem);
        return nullptr;
    }

    prepareAgxNir(nir);

    agx_shader_key key{};
    agx_shader_part part{};
    agx_compile_shader_nir(nir, &key, nullptr, &part);

    auto out = std::make_unique<CompiledKernel>();
    out->name = ainfo.entry_point ? ainfo.entry_point : (nir->info.name ? nir->info.name : "agx_kernel");
    out->resources = copyResources(ainfo);
    const uint32_t instrlen = std::max<uint32_t>(1u, (part.info.binary_size + 127u) / 128u);
    out->words.resize(size_t(instrlen) * 32u, 0x00660066u); /* pad with G10P stop (0x66, 0x00) */
    if (part.binary && part.info.binary_size > 0) {
        uint8_t* dst = reinterpret_cast<uint8_t*>(out->words.data());
        memcpy(dst, part.binary, part.info.binary_size);
        /* Patch trailing Mesa G13G stop (0x88, 0x00) -> Apple A11 G10P stop (0x66, 0x00) */
        if (part.info.binary_size >= 2u &&
            dst[part.info.binary_size - 2u] == 0x88u &&
            dst[part.info.binary_size - 1u] == 0x00u) {
            dst[part.info.binary_size - 2u] = 0x66u;
        }
    }
    out->kernel.words = out->words.data();
    out->kernel.numWords = uint32_t(out->words.size());
    out->kernel.instrlen = instrlen;
    out->kernel.numwgConstRegid = kNoConstRegid;
    out->kernel.driverParamsOffsetVec4 = -1;
    out->kernel.maxReg = int32_t(part.info.nr_gprs);
    out->kernel.name = out->name.c_str();
    out->kernel.localSize[0] = nir->info.workgroup_size[0];
    out->kernel.localSize[1] = nir->info.workgroup_size[1];
    out->kernel.localSize[2] = nir->info.workgroup_size[2];
    out->kernel.localSizeVariable = nir->info.workgroup_size_variable ||
                                    (nir->info.workgroup_size[0] == 0 || nir->info.workgroup_size[1] == 0 || nir->info.workgroup_size[2] == 0);
    out->threadgroupBytes = part.info.local_size;
    fprintf(stderr, "agx_compiler: compiled compute '%s' -> %u bytes AGX ISA (gprs=%u, local=%u, res=%zu)\n",
            out->name.c_str(), part.info.binary_size, part.info.nr_gprs, part.info.local_size, out->resources.size());
    fflush(stderr);

    free(part.binary);
    ralloc_free(mem);
    return out;
}

std::unique_ptr<CompiledStage> compileStage(const void* bitcode, size_t size, std::string* why, const FunctionConstants& constants,
                                            uint32_t iboBase, const KnownBuffer*, uint32_t) {
    void* mem = ralloc_context(nullptr);
    auto fcs = buildConstants(constants);
    air_to_nir_options aopts{};
    aopts.constants = fcs.empty() ? nullptr : fcs.data();
    aopts.num_constants = unsigned(fcs.size());
    aopts.library_wrapper = true;
    air_shader_info ainfo{};
    const char* err = nullptr;
    nir_shader* nir = air_to_nir(mem, bitcode, size, nullptr, &aopts, &agx_nir_options, &ainfo, &err);
    if (!nir) {
        refuse(why, std::string("AGX compileStage air_to_nir failed: ") + (err ? err : "unknown"));
        ralloc_free(mem);
        return nullptr;
    }
    if (nir->info.stage != MESA_SHADER_VERTEX && nir->info.stage != MESA_SHADER_FRAGMENT) {
        refuse(why, "AGX compileStage: not a vertex or fragment stage");
        ralloc_free(mem);
        return nullptr;
    }

    prepareAgxNir(nir);

    agx_shader_key key{};
    agx_shader_part part{};
    agx_compile_shader_nir(nir, &key, nullptr, &part);

    auto out = std::make_unique<CompiledStage>();
    out->name = ainfo.entry_point ? ainfo.entry_point : (nir->info.name ? nir->info.name : "agx_stage");
    out->resources = copyResources(ainfo);
    out->iboBase = iboBase;
    const uint32_t instrlen = std::max<uint32_t>(1u, (part.info.binary_size + 127u) / 128u);
    out->words.resize(size_t(instrlen) * 32u, 0x00660066u); /* pad with G10P stop (0x66, 0x00) */
    if (part.binary && part.info.binary_size > 0) {
        uint8_t* dst = reinterpret_cast<uint8_t*>(out->words.data());
        memcpy(dst, part.binary, part.info.binary_size);
        /* Patch trailing Mesa G13G stop (0x88, 0x00) -> Apple A11 G10P stop (0x66, 0x00) */
        if (part.info.binary_size >= 2u &&
            dst[part.info.binary_size - 2u] == 0x88u &&
            dst[part.info.binary_size - 1u] == 0x00u) {
            dst[part.info.binary_size - 2u] = 0x66u;
        }
    }
    out->stage.kind = (nir->info.stage == MESA_SHADER_VERTEX) ? uint8_t(kStageVertex) : uint8_t(kStageFragment);
    out->stage.k.words = out->words.data();
    out->stage.k.numWords = uint32_t(out->words.size());
    out->stage.k.instrlen = instrlen;
    out->stage.k.numwgConstRegid = kNoConstRegid;
    out->stage.k.driverParamsOffsetVec4 = -1;
    out->stage.k.maxReg = int32_t(part.info.nr_gprs);
    out->stage.k.name = out->name.c_str();
    fprintf(stderr, "agx_compiler: compiled stage=%d '%s' -> %u bytes AGX ISA (gprs=%u, res=%zu)\n",
            int(nir->info.stage), out->name.c_str(), part.info.binary_size, part.info.nr_gprs, out->resources.size());
    fflush(stderr);

    free(part.binary);
    ralloc_free(mem);
    return out;
}

std::unique_ptr<CompiledProgram> linkProgram(std::shared_ptr<CompiledStage> vs, std::shared_ptr<CompiledStage> fs, PixelFormat,
                                             std::string* why) {
    if (!vs || !fs) {
        refuse(why, "AGX linkProgram needs both vertex and fragment stages");
        return nullptr;
    }
    auto out = std::make_unique<CompiledProgram>();
    out->vs = std::move(vs);
    out->fs = std::move(fs);
    out->name = out->vs->name + "+" + out->fs->name;
    out->program.vs = out->vs->stage;
    out->program.fs = out->fs->stage;
    out->program.ssboWrites = uint8_t((out->vs->writesMemory ? 1 : 0) | (out->fs->writesMemory ? 2 : 0));
    out->program.name = out->name.c_str();
    return out;
}

bool functionReflection(const void* bitcode, size_t size, std::string* text, std::string* why) {
    void* mem = ralloc_context(nullptr);
    const char* out = nullptr;
    const char* error = nullptr;
    const int n = air_module_reflection(mem, bitcode, size, &out, &error);
    if (n < 0) {
        ralloc_free(mem);
        return refuse(why, std::string("AIR reflection failed: ") + (error ? error : "unknown"));
    }
    *text = out ? out : "";
    ralloc_free(mem);
    return true;
}

bool argumentBufferLayout(const void* bitcode, size_t size, uint32_t set, std::vector<std::pair<uint32_t, uint32_t>>* members, std::string* why) {
    void* mem = ralloc_context(nullptr);
    air_to_nir_options options{};
    options.interface_only = true;
    air_shader_info info{};
    const char* error = nullptr;
    nir_shader* nir = air_to_nir(mem, bitcode, size, nullptr, &options, &agx_nir_options, &info, &error);
    if (!nir) {
        ralloc_free(mem);
        return refuse(why, std::string("AIR interface failed: ") + (error ? error : "unknown"));
    }
    members->clear();
    for (unsigned i = 0; i < info.num_resources; i++) {
        const air_resource& r = info.resources[i];
        if (r.argbuf_set == set && !r.argbuf_whole) members->emplace_back(r.argbuf_id, r.argbuf_offset);
    }
    ralloc_free(mem);
    if (members->empty()) {
        return refuse(why, "no argument buffer at index " + std::to_string(set));
    }
    std::sort(members->begin(), members->end());
    return true;
}

bool bindArgumentBuffers(const std::vector<Resource>& resources, Bindings* b, std::vector<std::shared_ptr<const void>>* kept, std::string* why) {
    const std::vector<Binding> sets = b->buffers;
    for (const Resource& r : resources) {
        if (r.argbufSet == ~0u) continue;
        switch (r.kind) {
        case Resource::kConstantBuffer:
        case Resource::kDeviceBuffer:
            if (r.index < b->buffers.size()) b->buffers[r.index] = Binding{};
            break;
        case Resource::kTexture:
        case Resource::kImage:
            if (r.index < b->textures.size()) b->textures[r.index] = nullptr;
            break;
        case Resource::kSampler:
            if (r.index < b->samplers.size()) b->samplers[r.index] = nullptr;
            break;
        default:
            break;
        }
        if (r.argbufSet >= sets.size() || sets[r.argbufSet].buffer == nullptr) {
            return refuse(why, "argument buffer " + std::to_string(r.argbufSet) + " is not bound");
        }
        const Binding& set = sets[r.argbufSet];
        if (r.argbufOffset == kArgbufWhole) {
            if (b->buffers.size() <= r.index) b->buffers.resize(r.index + 1);
            b->buffers[r.index] = set;
            continue;
        }
        const uint64_t bound = set.offset <= set.buffer->length() ? set.buffer->length() - set.offset : 0;
        if (set.buffer->contents() == nullptr || set.offset > set.buffer->length() || r.argbufOffset > bound || 8 > bound - r.argbufOffset) {
            return refuse(why, "argument buffer member out of bounds");
        }
        uint64_t word = 0;
        memcpy(&word, static_cast<const uint8_t*>(set.buffer->contents()) + set.offset + r.argbufOffset, 8);
        if (word == 0) continue;
        switch (r.kind) {
        case Resource::kConstantBuffer:
        case Resource::kDeviceBuffer: {
            uint64_t offset = 0;
            std::shared_ptr<Buffer> buffer = bufferAt(word, &offset);
            if (!buffer) continue;
            if (b->buffers.size() <= r.index) b->buffers.resize(r.index + 1);
            b->buffers[r.index] = Binding{buffer.get(), offset};
            kept->push_back(buffer);
            break;
        }
        case Resource::kTexture:
        case Resource::kImage: {
            std::shared_ptr<Texture> t = Texture::byResourceId(word);
            if (!t) continue;
            if (b->textures.size() <= r.index) b->textures.resize(r.index + 1, nullptr);
            b->textures[r.index] = t.get();
            kept->push_back(t);
            break;
        }
        case Resource::kSampler: {
            const Sampler* s = samplerById(word);
            if (!s) continue;
            if (b->samplers.size() <= r.index) b->samplers.resize(r.index + 1, nullptr);
            b->samplers[r.index] = s;
            break;
        }
        default:
            break;
        }
    }
    return true;
}

bool preferWithoutPreamble(const Kernel& with, const Kernel& without) {
    return without.pvtmemSize < with.pvtmemSize || (without.pvtmemSize == with.pvtmemSize && without.maxReg < with.maxReg);
}

}  // namespace hakios::metal
