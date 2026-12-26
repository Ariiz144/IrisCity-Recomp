#pragma once

#include "shader.h"
#include "shader_code.h"

struct StringBuffer
{
    std::string out;

    template<class... Args>
    void print(fmt::format_string<Args...> fmt, Args&&... args)
    {
        fmt::vformat_to(std::back_inserter(out), fmt.get(), fmt::make_format_args(args...));
    }

    template<class... Args>
    void println(fmt::format_string<Args...> fmt, Args&&... args)
    {
        fmt::vformat_to(std::back_inserter(out), fmt.get(), fmt::make_format_args(args...));
        out += '\n';
    }
};

struct ShaderRecompiler : StringBuffer
{
    uint32_t indentation = 0;
    bool usesCoissue = false;
    bool isPixelShader = false;
    const uint8_t* constantTableData = nullptr;
    std::unordered_map<uint32_t, VertexElement> vertexElements;
    // GTA V: the last full vertex fetch (mini fetches reuse its index, slot and stride).
    VertexFetchInstruction lastFullVertexFetch{};
    // GTA V: r0.x starts as the vertex index; once the shader writes it, a fetch from r0.x reads
    // a computed element (vfetchIndirect) rather than this vertex's input.
    bool vertexIndexOverwritten = false;
    std::unordered_map<uint32_t, std::string> interpolators;
    std::unordered_map<uint32_t, const ConstantInfo*> float4Constants;
    std::unordered_map<uint32_t, const char*> boolConstants;
    std::unordered_map<uint32_t, const char*> samplers;
    std::unordered_map<uint32_t, uint32_t> ifEndLabels;
    std::set<std::string> hoistedTex2DSlots;       // slots whose Texture2D handle is hoisted
    std::set<std::string> hoistedTex2DSampSlots;   // subset needing sampler
    std::set<std::string> hoistedTex2DDimsSlots;   // subset needing dims (2DPointInv)
    std::set<std::string> hoistedTex2DInvSlots;    // subset needing invDims (2DInv / 2DLodInv)
    uint32_t specConstantsMask = 0;
    uint32_t pixelOutputs = 0;  // PIXEL_SHADER_OUTPUT_* of the shader being recompiled

#ifdef UNLEASHED_RECOMP
    bool hasMtxProjection = false;
    bool hasMtxPrevInvViewProjection = false;
#endif

    void indent()
    {
        for (uint32_t i = 0; i < indentation; i++)
            out += '\t';
    }

    void printDstSwizzle(uint32_t dstSwizzle, bool operand);
    void printDstSwizzle01(uint32_t dstRegister, uint32_t dstSwizzle);

    void recompile(const VertexFetchInstruction& instr, uint32_t address);
    void recompile(const TextureFetchInstruction& instr, bool bicubic);
    void recompile(const AluInstruction& instr);

    void recompile(const uint8_t* shaderData, const std::string_view& include);
};
