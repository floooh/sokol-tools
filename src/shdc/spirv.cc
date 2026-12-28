/*
    compile GLSL to SPIRV, wrapper around https://github.com/KhronosGroup/glslang
*/
#include <stdlib.h>
#include "spirv.h"
#include "fmt/format.h"
#include "pystring.h"
#include "glslang/Public/ShaderLang.h"
#include "glslang/Public/ResourceLimits.h"
#include "glslang/Include/Types.h"
#include "SPIRV/GlslangToSpv.h"
#include "spirv-tools/libspirv.hpp"
#include "spirv-tools/optimizer.hpp"
#include "source/opt/build_module.h"
#include "source/opt/ir_context.h"
#include "util.h"

namespace shdc {

using namespace refl;

void Spirv::initialize_spirv_tools() {
    glslang::InitializeProcess();
}

void Spirv::finalize_spirv_tools() {
    glslang::FinalizeProcess();
}

// defined at end of file
extern const TBuiltInResource DefaultTBuiltInResource;

struct MergedSource {
    std::string src;
    int linenr_offset = 0;
};

/* merge shader snippet source into a single string */
static MergedSource merge_source(const Input& inp, const Snippet& snippet, Slang::Enum slang, const std::vector<std::string>& defines) {
    MergedSource res;
    res.linenr_offset += 1;
    res.src = "#version 450\n";
    if (Slang::is_glsl(slang)) {
        res.linenr_offset += 1;
        res.src += "#define SOKOL_GLSL (1)\n";
    }
    if (Slang::is_hlsl(slang)) {
        res.linenr_offset += 1;
        res.src += "#define SOKOL_HLSL (1)\n";
    }
    if (Slang::is_msl(slang)) {
        res.linenr_offset += 1;
        res.src += "#define SOKOL_MSL (1)\n";
    }
    if (Slang::is_wgsl(slang)) {
        res.linenr_offset += 1;
        res.src += "#define SOKOL_WGSL (1)\n";
    }
    for (const std::string& define : defines) {
        res.linenr_offset += 1;
        res.src += fmt::format("#define {} (1)\n", define);
    }
    for (const ConstTag& c: inp.consts) {
        res.linenr_offset += 1;
        res.src += fmt::format("const {} {} = {};\n", ConstTag::type_to_str(c.type), c.name, c.value_as_glsl());
    }
    for (int line_index : snippet.lines) {
        res.src += fmt::format("{}\n", inp.lines[line_index].line);
    }
    return res;
}

/* this is a clone of SpvTools.cpp/SpirvToolsLegalize with better control over
    what optimization passes are run (some passes may generate shader code
    which translates to valid GLSL, but invalid WebGL GLSL - e.g. simple
    bounded for-loops are converted to what looks like an unbounded loop
    ("for (;;) { }") to WebGL
*/
static void spirv_optimize(Slang::Enum slang, std::vector<uint32_t>& spirv) {
    spv_target_env target_env;
    target_env = SPV_ENV_UNIVERSAL_1_2;
    spvtools::Optimizer optimizer(target_env);
    optimizer.SetMessageConsumer(
        [](spv_message_level_t level, const char *source, const spv_position_t &position, const char *message) {
            // FIXME
        });

    optimizer.RegisterPass(spvtools::CreateDeadBranchElimPass());
/*
    optimizer.RegisterPass(spvtools::CreateMergeReturnPass());
    optimizer.RegisterPass(spvtools::CreateInlineExhaustivePass());
*/
    optimizer.RegisterPass(spvtools::CreateEliminateDeadFunctionsPass());
    optimizer.RegisterPass(spvtools::CreateScalarReplacementPass());
    optimizer.RegisterPass(spvtools::CreateLocalAccessChainConvertPass());
    optimizer.RegisterPass(spvtools::CreateLocalSingleBlockLoadStoreElimPass());
    optimizer.RegisterPass(spvtools::CreateLocalSingleStoreElimPass());
    optimizer.RegisterPass(spvtools::CreateSimplificationPass());
    optimizer.RegisterPass(spvtools::CreateAggressiveDCEPass(true));    // NOTE: call the "preserveInterface" version of CreateAggressiveDCEPass()
    optimizer.RegisterPass(spvtools::CreateVectorDCEPass());
    optimizer.RegisterPass(spvtools::CreateDeadInsertElimPass());
    optimizer.RegisterPass(spvtools::CreateAggressiveDCEPass(true));
    optimizer.RegisterPass(spvtools::CreateDeadBranchElimPass());
// NOTE: it's the BlockMergePass which moves the init statement of a for-loop
//       out of the for-statement, which makes it invalid for WebGL
//    optimizer.RegisterPass(spvtools::CreateBlockMergePass());
// NOTE: this is the pass which may create invalid WebGL code
//    optimizer.RegisterPass(spvtools::CreateLocalMultiStoreElimPass());
    optimizer.RegisterPass(spvtools::CreateIfConversionPass());
    optimizer.RegisterPass(spvtools::CreateSimplificationPass());
    optimizer.RegisterPass(spvtools::CreateAggressiveDCEPass(true));
    optimizer.RegisterPass(spvtools::CreateVectorDCEPass());
    optimizer.RegisterPass(spvtools::CreateDeadInsertElimPass());
    optimizer.RegisterPass(spvtools::CreateRedundancyEliminationPass());
    optimizer.RegisterPass(spvtools::CreateAggressiveDCEPass(true));
    optimizer.RegisterPass(spvtools::CreateCFGCleanupPass());

    spvtools::OptimizerOptions spvOptOptions;
    spvOptOptions.set_run_validator(false); // The validator may run as a separate step later on
    optimizer.Run(spirv.data(), spirv.size(), &spirv, spvOptOptions);
}

// compile a shader to SPIRV
static bool compile(Input& inp, EShLanguage stage, Slang::Enum slang, const MergedSource& source, int snippet_index, Spirv& out_spirv) {
    const char* sources[1] = { source.src.c_str() };
    const int sourcesLen[1] = { (int) source.src.length() };
    const char* sourcesNames[1] = { inp.base_path.c_str() };
    const int linenr_offset = source.linenr_offset;

    SpirvBlob spirv_blob = SpirvBlob(snippet_index);

    // compile GLSL vertex- or fragment-shader
    glslang::TShader shader(stage);
    // FIXME: add custom defines here: compiler.addProcess(...)
    shader.setStringsWithLengthsAndNames(sources, sourcesLen, sourcesNames, 1);
    shader.setEnvInput(glslang::EShSourceGlsl, stage, glslang::EShClientVulkan, 100);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_0);
    shader.setEnvTarget(glslang::EshTargetSpv, glslang::EShTargetSpv_1_0);
    shader.setAutoMapLocations(true);
    bool parse_success = shader.parse(GetDefaultResources(), 100, false, EShMsgDefault);
    util::infolog_to_errors(shader.getInfoLog(), inp, snippet_index, linenr_offset, out_spirv.errors);
    util::infolog_to_errors(shader.getInfoDebugLog(), inp, snippet_index, linenr_offset, out_spirv.errors);
    if (!parse_success) {
        return false;
    }

    // "link" into a program
    glslang::TProgram program;
    program.addShader(&shader);
    bool link_success = program.link(EShMsgDefault);
    util::infolog_to_errors(program.getInfoLog(), inp, snippet_index, linenr_offset, out_spirv.errors);
    util::infolog_to_errors(program.getInfoDebugLog(), inp, snippet_index, linenr_offset, out_spirv.errors);
    if (!link_success) {
        return false;
    }
    bool map_success = program.mapIO();
    util::infolog_to_errors(program.getInfoLog(), inp, snippet_index, linenr_offset, out_spirv.errors);
    util::infolog_to_errors(program.getInfoDebugLog(), inp, snippet_index, linenr_offset, out_spirv.errors);
    if (!map_success) {
        return false;
    }

    // extract binding information and allocate backend-specific slots
    std::string errmsg;
    bool refl_res = program.buildReflection(EShReflectionSeparateBuffers);
    if (!refl_res) {
        out_spirv.errors.push_back(inp.error(0, "program.buildReflection() failed!"));
    }
    for (int i = 0; i < program.getNumUniformBlocks(); i++) {
        const auto& ub = program.getUniformBlock(i);
        const BindSlot bindslot = BindSlot(ub.getBinding(), ub.name, BindSlot::Type::UniformBlock);
        if (!spirv_blob.bindings.add(bindslot, errmsg)) {
            out_spirv.errors.push_back(inp.error(0, errmsg));
            return false;
        }
    }
    for (int i = 0; i < program.getNumBufferBlocks(); i++) {
        const auto& sbuf = program.getBufferBlock(i);
        const int qual = sbuf.getType()->getQualifier().readonly ? BindSlot::Qualifier::ReadOnly : 0;
        const BindSlot bindslot = BindSlot(sbuf.getBinding(), sbuf.name, BindSlot::Type::StorageBuffer, qual);
        if (!spirv_blob.bindings.add(bindslot, errmsg)) {
            out_spirv.errors.push_back(inp.error(0, errmsg));
            return false;
        }
    }
    for (int i = 0; i < program.getNumUniformVariables(); i++) {
        const auto& uniform = program.getUniform(i);
        BindSlot::Type type = BindSlot::Type::Invalid;
        if (uniform.getType()->getSampler().sampler) {
            type = BindSlot::Type::Sampler;
        } else if (uniform.getType()->isTexture()) {
            type = BindSlot::Type::Texture;
        } else if (uniform.getType()->isImage()) {
            type = BindSlot::Type::StorageImage;
        }
        if (type != BindSlot::Type::Invalid) {
            const int qual = uniform.getType()->getQualifier().writeonly ? BindSlot::Qualifier::WriteOnly : 0;
            const BindSlot bindslot = BindSlot(uniform.getBinding(), uniform.name, type, qual);
            if (!spirv_blob.bindings.add(bindslot, errmsg)) {
                out_spirv.errors.push_back(inp.error(0, errmsg));
                return false;
            }
        }
    }
    for (int i = 0; i < program.getNumPipeOutputs(); i++) {
        const auto& output = program.getPipeOutput(i);
        if (output.getType()->isBuiltIn()) {
            continue;
        }
        // the next skip should actually never happen
        if (!output.getType()->getQualifier().hasLocation()) {
            fmt::print(stderr, "Fragment shader output without location, this can't happen, please report a bug!");
            continue;
        }
        spirv_blob.bindings.track_fs_output_location((int)output.layoutLocation());
    }
    spirv_blob.bindings.allocate_backend_slots(ShaderStage::from_glsang_eshlangauge(stage));

    // translate intermediate representation to SPIRV
    const glslang::TIntermediate* im = program.getIntermediate(stage);
    assert(im);
    spv::SpvBuildLogger spv_logger;
    glslang::SpvOptions spv_options;
    // disable the optimizer passes, we'll run our own after the translation
    spv_options.generateDebugInfo = false;
    spv_options.stripDebugInfo = false; // NOTE: don't set this to true as the info is needed for reflection!
    spv_options.disableOptimizer = true;
    spv_options.optimizeSize = true;
    spv_options.disassemble = false;
    spv_options.validate = false;
    spv_options.emitNonSemanticShaderDebugInfo = false;
    spv_options.emitNonSemanticShaderDebugSource = false;
    spirv_blob.source = source.src;
    glslang::GlslangToSpv(*im, spirv_blob.bytecode, &spv_logger, &spv_options);
    std::string spirv_log = spv_logger.getAllMessages();
    if (!spirv_log.empty()) {
        // FIXME: need to parse string for errors and translate to ErrMsg objects?
        // haven't seen a case yet where this generates log messages
        fmt::print(stderr, "{}", spirv_log);
    }
    // run optimizer passes
    spirv_optimize(slang, spirv_blob.bytecode);

    // and done
    out_spirv.blobs.push_back(spirv_blob);
    return true;
}

// compile all shader-snippets into SPIRV bytecode
Spirv Spirv::compile_glsl_and_extract_bindings(Input& inp, Slang::Enum slang, const std::vector<std::string>& defines) {
    Spirv out_spirv;

    // compile shader-snippets
    int snippet_index = 0;
    for (const Snippet& snippet: inp.snippets) {
        const MergedSource src = merge_source(inp, snippet, slang, defines);
        // NOTE: if compilation fails, out_spirv contains error list
        switch (snippet.type) {
            case Snippet::VS:
                if (!compile(inp, EShLangVertex, slang, src, snippet_index, out_spirv)) {
                    return out_spirv;
                }
                break;
            case Snippet::FS:
                if (!compile(inp, EShLangFragment, slang, src, snippet_index, out_spirv)) {
                    return out_spirv;
                }
                break;
            case Snippet::CS:
                if (!compile(inp, EShLangCompute, slang, src, snippet_index, out_spirv)) {
                    return out_spirv;
                }
                break;
            default:
                break;
        }
        snippet_index++;
    }
    // when arriving here, no compile errors occurred
    // spirv.bytecodes array contains the SPIRV-bytecode
    // for each shader snippet
    return out_spirv;
}

bool Spirv::write_to_file(const Args& args, const Input& inp, Slang::Enum slang) {
    std::string base_dir;
    std::string base_filename;
    // NOTE: derive filenames from the output path to avoid clashes between parallel runs
    pystring::os::path::split(base_dir, base_filename, args.output);
    std::string base_path = fmt::format("{}{}_{}_", args.tmpdir, base_filename, Slang::to_str(slang));
    for (const SpirvBlob& blob: blobs) {
        const Snippet& snippet = inp.snippets[blob.snippet_index];
        {
            const std::string path = fmt::format("{}{}.spv", base_path, snippet.name);
            FILE* fp = fopen(path.c_str(), "wb");
            if (fp) {
                fwrite(blob.bytecode.data(), sizeof(uint32_t), blob.bytecode.size(), fp);
                fclose(fp);
            } else {
                fmt::print("Failed to open '{}' for writing!\n", path);
                return false;
            }
        }
        {
            const std::string path = fmt::format("{}{}.glsl", base_path, snippet.name);
            FILE* fp = fopen(path.c_str(), "w");
            if (fp) {
                fwrite(blob.source.c_str(), 1, blob.source.length(), fp);
                fclose(fp);
            } else {
                fmt::print("Failed to open '{}' for writing!\n", path);
                return false;
            }
        }
    }
    return true;
}

// Work around a Tint crash with multisampled textures.
//
// For 'texelFetch(sampler2DMS(tex, smp), ...)', glslang combines the texture and
// sampler (OpSampledImage), and then immediately extracts the texture again (OpImage).
// Tint doesn't support OpSampledImage on multisampled textures, and stops with an
// internal compiler error.
//
// The sampler isn't needed for a texelFetch, so this skips the round trip: whatever
// used the extracted texture now uses the original texture directly, and the
// instructions which are no longer needed are removed.
//
// NOTE: this isn't in spirvcross.cc next to wgsl_patch_bind_slots(), because the
// SPIRV-Tools headers needed here can't be included together with SPIRV-Cross.
void Spirv::wgsl_patch_multisampled_images(std::vector<uint32_t>& inout_bytecode) {
    using namespace spvtools::opt;
    std::unique_ptr<IRContext> ctx = spvtools::BuildModule(SPV_ENV_UNIVERSAL_1_2,
        [](spv_message_level_t, const char*, const spv_position_t&, const char*) { },
        inout_bytecode.data(), inout_bytecode.size());
    if (!ctx) {
        return;
    }
    analysis::DefUseManager* def_use = ctx->get_def_use_mgr();
    std::vector<Instruction*> op_images;
    ctx->module()->ForEachInst([&](Instruction* inst) {
        if (inst->opcode() != spv::Op::OpImage) {
            return;
        }
        const Instruction* sampled_image = def_use->GetDef(inst->GetSingleWordInOperand(0));
        if (!sampled_image || (sampled_image->opcode() != spv::Op::OpSampledImage)) {
            return;
        }
        const Instruction* image = def_use->GetDef(sampled_image->GetSingleWordInOperand(0));
        const Instruction* image_type = image ? def_use->GetDef(image->type_id()) : nullptr;
        // operand 4 of OpTypeImage is the 'multisampled' flag
        if (image_type && (image_type->opcode() == spv::Op::OpTypeImage) && (image_type->GetSingleWordInOperand(4) == 1)) {
            op_images.push_back(inst);
        }
    });
    if (op_images.empty()) {
        return;
    }
    for (Instruction* op_image: op_images) {
        Instruction* sampled_image = def_use->GetDef(op_image->GetSingleWordInOperand(0));
        ctx->ReplaceAllUsesWith(op_image->result_id(), sampled_image->GetSingleWordInOperand(0));
        ctx->KillInst(op_image);
        // only remove the combined image-sampler (and the sampler load) if nothing else uses it
        if (def_use->NumUses(sampled_image) == 0) {
            Instruction* sampler = def_use->GetDef(sampled_image->GetSingleWordInOperand(1));
            ctx->KillInst(sampled_image);
            if (sampler && (sampler->opcode() == spv::Op::OpLoad) && (def_use->NumUses(sampler) == 0)) {
                ctx->KillInst(sampler);
            }
        }
    }
    inout_bytecode.clear();
    ctx->module()->ToBinary(&inout_bytecode, false);
}

void Spirv::dump_debug(const Input& inp, ErrMsg::Format err_fmt) const {
    fmt::print(stderr, "Spirv:\n");
    if (errors.size() > 0) {
        fmt::print(stderr, "  error:\n");
        for (const ErrMsg& err: errors) {
            fmt::print(stderr, "    {}\n", err.as_string(err_fmt));
        }
        fmt::print(stderr, "\n");
    } else {
        fmt::print(stderr, "  errors: none\n\n");
    }
    for (const SpirvBlob& blob : blobs) {
        fmt::print(stderr, "  snippet: {}\n", inp.snippets[blob.snippet_index].name);
        fmt::print(stderr, "  bindings:\n");
        blob.bindings.dump_debug();
        fmt::print(stderr, "  source:\n", inp.snippets[blob.snippet_index].name);
        std::vector<std::string> src_lines;
        pystring::splitlines(blob.source, src_lines);
        for (const std::string& src_line: src_lines) {
            fmt::print(stderr, "    {}\n", src_line);
        }
        fmt::print(stderr, "\n");

        fmt::print(stderr, "  spirv:\n", inp.snippets[blob.snippet_index].name);
        spvtools::SpirvTools spirv_tools(SPV_ENV_OPENGL_4_5);
        std::string dasm_str;
        spirv_tools.Disassemble(blob.bytecode, &dasm_str, spvtools::SpirvTools::kDefaultDisassembleOption);
        std::vector<std::string> dasm_lines;
        pystring::splitlines(dasm_str, dasm_lines);
        for (const std::string& dasm_line: dasm_lines) {
            fmt::print(stderr, "    {}\n", dasm_line);
        }
        fmt::print(stderr, "\n");
    }
    fmt::print(stderr, "  bindings:\n");
    fmt::print(stderr, "    uniform blocks:\n");
    fmt::print(stderr, "\n");
}

} // namespace shdc
