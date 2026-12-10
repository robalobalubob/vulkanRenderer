/**
 * @file Config.hpp
 * @brief Engine configuration structures
 * 
 * Contains configuration structures for initializing the Vulkan engine.
 * Provides sensible defaults that can be overridden by applications.
 */

#pragma once

#include <string>
#include <cstdint>

namespace vkeng {

    /**
     * @struct Config
     * @brief Root configuration structure for the engine
     * 
     * Contains nested configuration structures for different engine subsystems.
     * All fields have sensible defaults for quick startup.
     */
    struct Config {
        /**
         * @struct Window
         * @brief Window creation configuration
         */
        struct Window {
            std::string title = "Vulkan Engine";    ///< Window title bar text
            uint32_t width = 800;                   ///< Initial window width in pixels
            uint32_t height = 600;                  ///< Initial window height in pixels
            bool resizable = true;                  ///< Allow user to resize window
        } window;

        /**
         * @struct Render
         * @brief Rendering configuration
         */
        struct Render {
            std::string vertexShaderPath = "shaders/vert.spv";      ///< Relative paths prefer build-staged shader output when available
            std::string fragmentShaderPath = "shaders/frag.spv";    ///< Relative paths prefer build-staged shader output when available
            uint32_t msaaSamples = 4;   ///< Scene MSAA samples per pixel; 1 disables MSAA. Clamped to the device.
        } render;

        /**
         * @struct Assets
         * @brief Asset loading configuration
         */
        struct Assets {
            std::string assetsPath = "assets/";     ///< Relative paths prefer build-staged assets when available
        } assets;

        /**
         * @struct Viewer
         * @brief Model viewer application configuration
         */
        struct Viewer {
            std::string modelPath = "cube.obj";     ///< Startup model path; relative paths prefer staged assets
            bool checkerFloor = false;              ///< Add a large checkerboard floor (texture filtering test)
            bool materialGrid = false;              ///< Show a metallic x roughness sphere grid instead of the model (PBR test)
            /// Image-based lighting: "" (none, flat ambient), "sky" (procedural test sky),
            /// "furnace" (uniform white environment, no lights, white grid: an energy test),
            /// or a path to an equirectangular .hdr image
            std::string environment;
            bool skybox = true;                     ///< Draw the environment behind the scene (with --env)
            bool overrideView = false;              ///< Start the orbit camera at viewYaw/viewPitch instead of the scene's default
            float viewYaw = 90.0f;                  ///< Degrees; 90 puts the camera on +z (see OrbitCameraController)
            float viewPitch = 0.0f;                 ///< Degrees
        } viewer;
    };

} // namespace vkeng
