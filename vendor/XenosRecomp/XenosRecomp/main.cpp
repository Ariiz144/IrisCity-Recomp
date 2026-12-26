#include "shader.h"
#include "shader_recompiler.h"
#include "dxc_compiler.h"

static std::unique_ptr<uint8_t[]> readAllBytes(const char* filePath, size_t& fileSize)
{
    fileSize = 0;
    FILE* file = fopen(filePath, "rb");
    if (!file) return nullptr;
    if (fseek(file, 0, SEEK_END) != 0) { fclose(file); return nullptr; }
    long sz = ftell(file);
    if (sz < 0) { fclose(file); return nullptr; }
    fileSize = size_t(sz);
    if (fseek(file, 0, SEEK_SET) != 0) { fclose(file); return nullptr; }
    auto data = std::make_unique<uint8_t[]>(fileSize);
    if (fileSize > 0 && fread(data.get(), 1, fileSize, file) != fileSize) { fclose(file); return nullptr; }
    fclose(file);
    return data;
}

static bool writeAllBytes(const char* filePath, const void* data, size_t dataSize)
{
    FILE* file = fopen(filePath, "wb");
    if (!file) return false;
    bool ok = (dataSize == 0) || (fwrite(data, 1, dataSize, file) == dataSize);
    return (fclose(file) == 0) && ok;
}

struct RecompiledShader
{
    uint8_t* data = nullptr;
    IDxcBlob* dxil = nullptr;
    std::vector<uint8_t> spirv;
    uint32_t specConstantsMask = 0;
};

int main(int argc, char** argv)
{
#ifndef XENOS_RECOMP_INPUT
    if (argc < 4)
    {
        printf("Usage: XenosRecomp [input path] [output path] [shader common header file path]");
        return 0;
    }
#endif

    const char* input =
#ifdef XENOS_RECOMP_INPUT 
        XENOS_RECOMP_INPUT
#else
        argv[1]
#endif
    ;

    const char* output =
#ifdef XENOS_RECOMP_OUTPUT 
        XENOS_RECOMP_OUTPUT
#else
        argv[2]
#endif
        ;
    
    const char* includeInput =
#ifdef XENOS_RECOMP_INCLUDE_INPUT
        XENOS_RECOMP_INCLUDE_INPUT
#else
        argv[3]
#endif
        ;

    size_t includeSize = 0;
    auto includeData = readAllBytes(includeInput, includeSize);
    if (!includeData)
    {
        fprintf(stderr, "Failed to read shader header: %s\n", includeInput);
        return 1;
    }
    std::string_view include(reinterpret_cast<const char*>(includeData.get()), includeSize);

    if (std::filesystem::is_directory(input))
    {
        std::vector<std::unique_ptr<uint8_t[]>> files;
        std::map<XXH64_hash_t, RecompiledShader> shaders;

        for (auto& file : std::filesystem::recursive_directory_iterator(input))
        {
            if (std::filesystem::is_directory(file))
            {
                continue;
            }
            
            size_t fileSize = 0;
            auto fileData = readAllBytes(file.path().string().c_str(), fileSize);
            if (!fileData) continue;
            bool foundAny = false;

            for (size_t i = 0; fileSize > sizeof(ShaderContainer) && i < fileSize - sizeof(ShaderContainer) - 1;)
            {
                auto shaderContainer = reinterpret_cast<const ShaderContainer*>(fileData.get() + i);
                uint64_t dataSize = uint64_t(shaderContainer->virtualSize) + uint64_t(shaderContainer->physicalSize);

                if ((shaderContainer->flags & 0xFFFFFF00) == 0x102A1100 &&
                    dataSize > sizeof(ShaderContainer) &&
                    dataSize <= (fileSize - i) &&
                    shaderContainer->field1C == 0 &&
                    shaderContainer->field20 == 0)
                {
                    XXH64_hash_t hash = XXH3_64bits(shaderContainer, size_t(dataSize));
                    auto shader = shaders.try_emplace(hash);
                    if (shader.second)
                    {
                        shader.first->second.data = fileData.get() + i;
                        foundAny = true;
                    }

                    i += size_t(dataSize);
                }
                else
                {
                    i += sizeof(uint32_t);
                }
            }

            if (foundAny)
                files.emplace_back(std::move(fileData));
        }

        std::atomic<uint32_t> progress = 0;
        std::atomic<bool> failed = false;

        std::for_each(std::execution::par, shaders.begin(), shaders.end(), [&](auto& hashShaderPair)
            {
                auto& shader = hashShaderPair.second;

                thread_local ShaderRecompiler recompiler;
                recompiler = {};
                recompiler.recompile(shader.data, include);

                shader.specConstantsMask = recompiler.specConstantsMask;

                thread_local DxcCompiler dxcCompiler;

#ifdef XENOS_RECOMP_DXIL
                shader.dxil = dxcCompiler.compile(recompiler.out, recompiler.isPixelShader, recompiler.specConstantsMask != 0, false);
                if (!shader.dxil || *(reinterpret_cast<uint32_t *>(shader.dxil->GetBufferPointer()) + 1) == 0)
                {
                    failed.store(true, std::memory_order_relaxed);
                    return;
                }
#endif

                IDxcBlob* spirv = dxcCompiler.compile(recompiler.out, recompiler.isPixelShader, false, true);
                if (!spirv)
                {
                    failed.store(true, std::memory_order_relaxed);
                    return;
                }

                bool result = smolv::Encode(spirv->GetBufferPointer(), spirv->GetBufferSize(), shader.spirv, smolv::kEncodeFlagStripDebugInfo);
                spirv->Release();
                if (!result)
                {
                    failed.store(true, std::memory_order_relaxed);
                    return;
                }

                size_t currentProgress = ++progress;
                if (!shaders.empty() && ((currentProgress % 10) == 0 || currentProgress == shaders.size()))
                    fmt::println("Recompiling shaders... {}%", currentProgress / float(shaders.size()) * 100.0f);
            });
        if (failed.load(std::memory_order_relaxed))
        {
            for (auto& [hash, shader] : shaders)
                if (shader.dxil) { shader.dxil->Release(); shader.dxil = nullptr; }
            return 1;
        }

        fmt::println("Creating shader cache...");

        StringBuffer f;
        f.println("#include \"shader_cache.h\"");
        f.println("ShaderCacheEntry g_shaderCacheEntries[] = {{");

        std::vector<uint8_t> dxil;
        std::vector<uint8_t> spirv;

        for (auto& [hash, shader] : shaders)
        {
            f.println("\t{{ 0x{:X}, {}, {}, {}, {}, {} }},",
                hash, dxil.size(), (shader.dxil != nullptr) ? shader.dxil->GetBufferSize() : 0, spirv.size(), shader.spirv.size(), shader.specConstantsMask);

            if (shader.dxil != nullptr)
            {
                dxil.insert(dxil.end(), reinterpret_cast<uint8_t *>(shader.dxil->GetBufferPointer()),
                    reinterpret_cast<uint8_t *>(shader.dxil->GetBufferPointer()) + shader.dxil->GetBufferSize());
            }
            
            spirv.insert(spirv.end(), shader.spirv.begin(), shader.spirv.end());
        }

        f.println("}};");

        fmt::println("Compressing DXIL cache...");

        int level = ZSTD_maxCLevel();

#ifdef XENOS_RECOMP_DXIL
        std::vector<uint8_t> dxilCompressed(ZSTD_compressBound(dxil.size()));
        const size_t dxilCompSize = ZSTD_compress(dxilCompressed.data(), dxilCompressed.size(), dxil.data(), dxil.size(), level);
        if (ZSTD_isError(dxilCompSize)) return 1;
        dxilCompressed.resize(dxilCompSize);

        f.print("const uint8_t g_compressedDxilCache[] = {{");

        for (auto data : dxilCompressed)
            f.print("{},", data);

        f.println("}};");
        f.println("const size_t g_dxilCacheCompressedSize = {};", dxilCompressed.size());
        f.println("const size_t g_dxilCacheDecompressedSize = {};", dxil.size());
#endif

        fmt::println("Compressing SPIRV cache...");

        std::vector<uint8_t> spirvCompressed(ZSTD_compressBound(spirv.size()));
        const size_t spirvCompSize = ZSTD_compress(spirvCompressed.data(), spirvCompressed.size(), spirv.data(), spirv.size(), level);
        if (ZSTD_isError(spirvCompSize)) return 1;
        spirvCompressed.resize(spirvCompSize);

        f.print("const uint8_t g_compressedSpirvCache[] = {{");

        for (auto data : spirvCompressed)
            f.print("{},", data);

        f.println("}};");

        f.println("const size_t g_spirvCacheCompressedSize = {};", spirvCompressed.size());
        f.println("const size_t g_spirvCacheDecompressedSize = {};", spirv.size());
        f.println("const size_t g_shaderCacheEntryCount = {};", shaders.size());

        for (auto& [hash, shader] : shaders)
            if (shader.dxil) { shader.dxil->Release(); shader.dxil = nullptr; }

        if (!writeAllBytes(output, f.out.data(), f.out.size())) return 1;
    }
    else
    {
        ShaderRecompiler recompiler;
        size_t fileSize = 0;
        auto data = readAllBytes(input, fileSize);
        if (!data || fileSize < sizeof(ShaderContainer))
        {
            fprintf(stderr, "Failed to read valid shader container: %s\n", input);
            return 1;
        }
        recompiler.recompile(data.get(), include);
        if (!writeAllBytes(output, recompiler.out.data(), recompiler.out.size())) return 1;
    }

    return 0;
}
