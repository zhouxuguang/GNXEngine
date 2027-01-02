#include "MeshletFrameWork.h"
#include <cstdio>
#include <filesystem>

int main(int argc, char* argv[])
{
    MeshletOptions options;
    bool validateBVH = false;
    const char* usage = "meshlet [model.meshlet] [--single] [--bvh] [--direct | --rebuild-bvh] [--benchmark]\n"
                        "        [--validate-lod [--sweep] [--capture-dir directory]]\n"
                        "meshlet [model.meshlet] [--single] --validate-bvh [--sweep]  (CPU only, no window)\n";
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--validate-lod")
            options.validate = true;
        else if (arg == "--validate-bvh")
            validateBVH = true;
        else if (arg == "--direct")
            options.direct = true;
        else if (arg == "--benchmark")
            options.benchmark = true;
        else if (arg == "--rebuild-bvh")
            options.rebuildBVH = true;
        else if (arg == "--single")
            options.singleOnly = true;
        else if (arg == "--bvh")
            options.bvh = true;
        else if (arg == "--sweep")
            options.sweep = true;
        else if (arg == "--capture-dir" && i + 1 < argc)
            options.captureDirectory = argv[++i];
        else if (arg == "--help")
        {
            std::fputs(usage, stdout);
            return 0;
        }
        else if (options.path.empty() && !arg.empty() && arg.front() != '-')
            options.path = arg;
        else
        {
            std::fputs(usage, stderr);
            return 2;
        }
    }
    if ((validateBVH && (options.validate || options.bvh || options.benchmark || options.direct || options.rebuildBVH)) ||
        (options.direct && options.rebuildBVH) || (options.benchmark && (options.validate || options.bvh)) ||
        (!options.validate && !options.captureDirectory.empty()) || (options.sweep && !options.validate && !validateBVH))
    {
        std::fputs(usage, stderr);
        return 2;
    }
    if (validateBVH)
        return MeshletFrameWork::ValidateBVH(options.path, options.sweep, options.singleOnly) ? 0 : 1;
    if (!options.captureDirectory.empty())
    {
        std::error_code ec;
        std::filesystem::create_directories(options.captureDirectory, ec);
        if (ec)
        {
            std::fprintf(stderr, "Cannot create capture directory: %s\n", ec.message().c_str());
            return 2;
        }
    }
    GNXEngine::WindowProps props("GNXEngine | Meshlet LOD", 1280U, 720U);
    MeshletFrameWork app(props, std::move(options));
    app.RunLoop();
    return app.ExitCode();
}
