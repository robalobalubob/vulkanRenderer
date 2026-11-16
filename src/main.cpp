#include "vulkan-engine/examples/TestSceneApp.hpp"
#include "vulkan-engine/core/Logger.hpp"
#include "vulkan-engine/core/Config.hpp"
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>

int main(int argc, char** argv) {
    // --capture <out.ppm>: render one frame, save it, and exit (as in the other apps).
    // There is no golden test: the scene animates with frame timing.
    std::string capturePath;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--capture") == 0 && i + 1 < argc) {
            capturePath = argv[++i];
        } else {
            std::fprintf(stderr, "Usage: test_scene [--capture <out.ppm>]\n");
            return EXIT_FAILURE;
        }
    }

    // Initialize logging system
    vkeng::Logger::getInstance().setLogLevel(vkeng::LogLevel::DEBUG);

    LOG_INFO(GENERAL, "Starting test scene...");

    try {
        vkeng::Config config;
        config.window.title = "vkeng - Test Scene";
        config.window.width = 1280;
        config.window.height = 720;
        config.window.resizable = true;

        LOG_INFO(GENERAL, "Initializing Vulkan systems...");
        vkeng::TestSceneApp app(config);
        if (!capturePath.empty()) {
            app.requestCapture(capturePath);
        }
        app.run();
        LOG_INFO(GENERAL, "Application completed successfully!");
    } catch (const std::exception& e) {
        LOG_CRITICAL(GENERAL, "Fatal error: {}", e.what());
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}