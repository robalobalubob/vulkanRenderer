#include "vulkan-engine/core/Config.hpp"
#include "vulkan-engine/core/Logger.hpp"
#include "vulkan-engine/examples/ModelViewerApp.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

int main(int argc, char** argv) {
    vkeng::Logger::getInstance().setLogLevel(vkeng::LogLevel::INFO);

    std::string capturePath;
    vkeng::Config config;
    config.window.title = "Vulkan Engine - Model Viewer";
    config.window.width = 1280;
    config.window.height = 720;
    config.window.resizable = true;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--capture" && i + 1 < argc) {
            capturePath = argv[++i];
        } else if (arg == "--checker-floor") {
            config.viewer.checkerFloor = true;
        } else if (arg == "--material-grid") {
            config.viewer.materialGrid = true;
        } else if (arg == "--env" && i + 1 < argc) {
            config.viewer.environment = argv[++i];
        } else if (arg == "--no-skybox") {
            config.viewer.skybox = false;
        } else if (arg == "--view" && i + 2 < argc) {
            config.viewer.overrideView = true;
            config.viewer.viewYaw = std::stof(argv[++i]);
            config.viewer.viewPitch = std::stof(argv[++i]);
        } else if (arg == "--msaa" && i + 1 < argc) {
            const int samples = std::atoi(argv[++i]);
            if (samples > 0) {
                config.render.msaaSamples = static_cast<uint32_t>(samples);
            }
        } else if (arg.rfind("--", 0) == 0) {
            std::fprintf(stderr, "Usage: model_viewer [model.obj|scene.gltf|scene.glb] [--checker-floor] [--material-grid] [--env sky|furnace|<file.hdr>] [--no-skybox] [--view <yaw> <pitch>] [--msaa <n>] [--capture <out.ppm>]\n");
            return EXIT_FAILURE;
        } else {
            config.viewer.modelPath = arg;
        }
    }

    try {
        LOG_INFO(GENERAL, "Starting ModelViewerApp with model {}", config.viewer.modelPath);
        vkeng::ModelViewerApp app(config);
        if (!capturePath.empty()) {
            app.requestCapture(capturePath);
        }
        app.run();
    } catch (const std::exception& e) {
        LOG_CRITICAL(GENERAL, "Fatal error: {}", e.what());
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
