/**
 * @file GltfDocument.hpp
 * @brief Reads a glTF 2.0 file (.gltf or .glb) into plain C++ structs
 *
 * This layer knows the file format and nothing about Vulkan. GltfSceneLoader
 * turns a Document into scene nodes, meshes, materials and textures.
 *
 * Key Concepts:
 * - Buffers are raw bytes: an external .bin file, a base64 data URI, or the
 *   BIN chunk of a .glb.
 * - A bufferView is a byte range of one buffer, optionally with a byteStride
 *   (the distance between consecutive elements when attributes are interleaved).
 * - An accessor says how to read a bufferView as typed elements: count, element
 *   type (SCALAR, VEC3, ...), component type (float, unsigned short, ...) and
 *   whether integers are "normalized" (mapped to 0..1 or -1..1).
 * - Everything refers to everything else by index into the top-level arrays;
 *   load() checks every index and every byte range, so later code can trust them.
 * - Images are kept encoded (PNG/JPEG bytes); decoding happens on upload.
 *
 * Supported: core glTF 2.0 with the metallic-roughness material model, and
 * KHR_lights_punctual (directional, point and spot lights).
 * Rejected with a clear error: files that list anything in extensionsRequired,
 * sparse accessors. Ignored (kept for a later stage): animation, skins, morph
 * targets, cameras, sampler settings.
 */

#pragma once

#include "vulkan-engine/core/Result.hpp"

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace vkeng {
namespace gltf {

/// Component types use the OpenGL enum values that glTF stores in the file.
enum ComponentType : uint32_t {
    kByte = 5120,
    kUnsignedByte = 5121,
    kShort = 5122,
    kUnsignedShort = 5123,
    kUnsignedInt = 5125,
    kFloat = 5126,
};

/// Primitive topology; only kTriangles is drawn by the scene loader.
enum PrimitiveMode : uint32_t {
    kPoints = 0,
    kLines = 1,
    kLineLoop = 2,
    kLineStrip = 3,
    kTriangles = 4,
    kTriangleStrip = 5,
    kTriangleFan = 6,
};

struct Buffer {
    std::vector<uint8_t> data;   ///< At least byteLength bytes
    size_t byteLength = 0;
};

struct BufferView {
    uint32_t buffer = 0;
    size_t byteOffset = 0;
    size_t byteLength = 0;
    uint32_t byteStride = 0;     ///< 0 means tightly packed
};

struct Accessor {
    int32_t bufferView = -1;     ///< -1: no data, every element is zero
    size_t byteOffset = 0;
    uint32_t componentType = kFloat;
    bool normalized = false;
    size_t count = 0;
    uint32_t components = 1;     ///< 1 SCALAR, 2 VEC2, 3 VEC3, 4 VEC4, 4/9/16 MAT2/3/4
    std::string type;            ///< "SCALAR", "VEC3", ... as written in the file
};

struct Image {
    std::string name;
    std::string uri;             ///< As written (empty for bufferView images); data URIs shortened in logs
    std::string mimeType;
    std::vector<uint8_t> encoded;  ///< The PNG/JPEG file bytes
};

struct Texture {
    int32_t source = -1;         ///< Image index
    int32_t sampler = -1;
};

/// A material's reference to a texture (textureInfo in the spec).
struct TextureRef {
    int32_t index = -1;          ///< Texture index, -1 if absent
    uint32_t texCoord = 0;       ///< Which TEXCOORD_n set
    float scale = 1.0f;          ///< normalTexture.scale or occlusionTexture.strength
};

enum class AlphaMode { Opaque, Mask, Blend };

struct Material {
    std::string name;
    glm::vec4 baseColorFactor{1.0f};
    TextureRef baseColorTexture;
    float metallicFactor = 1.0f;     ///< glTF defaults are 1, not 0
    float roughnessFactor = 1.0f;
    TextureRef metallicRoughnessTexture;
    TextureRef normalTexture;
    TextureRef occlusionTexture;
    TextureRef emissiveTexture;
    glm::vec3 emissiveFactor{0.0f};
    AlphaMode alphaMode = AlphaMode::Opaque;
    float alphaCutoff = 0.5f;
    bool doubleSided = false;
};

struct Primitive {
    // Accessor indices, -1 if the attribute is absent
    int32_t position = -1;
    int32_t normal = -1;
    int32_t tangent = -1;
    int32_t texcoord0 = -1;
    int32_t color0 = -1;
    int32_t indices = -1;        ///< -1: non-indexed, vertices taken in order
    int32_t material = -1;       ///< -1: the default material
    uint32_t mode = kTriangles;
};

struct Mesh {
    std::string name;
    std::vector<Primitive> primitives;
};

/// A KHR_lights_punctual light. It shines down its node's local -Z axis.
struct Light {
    enum class Type { Directional, Point, Spot };
    std::string name;
    Type type = Type::Point;
    glm::vec3 color{1.0f};
    float intensity = 1.0f;       ///< Directional: lux (lm/m^2). Point and spot: candela (lm/sr)
    float range = 0.0f;           ///< 0: unlimited (pure inverse-square falloff)
    float innerConeAngle = 0.0f;  ///< Spot only, radians from the axis
    float outerConeAngle = 0.7853981634f;   ///< Spot only, radians; the spec's default is pi/4
};

struct Node {
    std::string name;
    int32_t mesh = -1;
    int32_t light = -1;           ///< Index into Document::lights, -1 if none
    std::vector<uint32_t> children;
    // A node has either a matrix or TRS; TRS defaults are the identity.
    bool hasMatrix = false;
    glm::mat4 matrix{1.0f};
    glm::vec3 translation{0.0f};
    glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};   ///< glm::quat is (w, x, y, z); the file stores x, y, z, w
    glm::vec3 scale{1.0f};

    /// @brief The node's transform relative to its parent: matrix, or T * R * S
    glm::mat4 localTransform() const;
};

struct Scene {
    std::string name;
    std::vector<uint32_t> nodes;   ///< Root nodes
};

struct Document {
    std::string generator;
    std::vector<Buffer> buffers;
    std::vector<BufferView> bufferViews;
    std::vector<Accessor> accessors;
    std::vector<Image> images;
    std::vector<Texture> textures;
    std::vector<Material> materials;
    std::vector<Mesh> meshes;
    std::vector<Node> nodes;
    std::vector<Scene> scenes;
    std::vector<Light> lights;                ///< KHR_lights_punctual
    int32_t scene = -1;                       ///< Default scene, -1 if unspecified
    std::vector<std::string> extensionsUsed;  ///< Optional extensions; ignored
    std::vector<std::string> warnings;        ///< Things skipped while loading
};

/**
 * @brief Loads a .gltf or .glb file and everything it references
 * @param path File path; external buffers and images resolve relative to its folder
 * @return The validated document, or an error naming the offending element
 */
Result<Document> loadFile(const std::string& path);

/**
 * @brief Parses a .gltf or .glb already in memory
 * @param bytes The file contents (a .glb is recognised by its magic number)
 * @param baseDir Folder for resolving relative URIs ("" for none)
 */
Result<Document> loadFromMemory(const std::vector<uint8_t>& bytes, const std::string& baseDir);

/**
 * @brief Reads an accessor as floats, count * components values
 *
 * Normalized integers are mapped as the spec says (unsigned: c / max,
 * signed: max(c / max, -1)); other integers are converted unchanged.
 */
Result<std::vector<float>> readFloats(const Document& doc, uint32_t accessor);

/**
 * @brief Reads a SCALAR accessor of unsigned byte, short or int as indices
 */
Result<std::vector<uint32_t>> readIndices(const Document& doc, uint32_t accessor);

/// @brief Decodes base64 (RFC 4648, with or without padding); returns false on bad input
bool decodeBase64(const std::string& text, std::vector<uint8_t>& out);

} // namespace gltf
} // namespace vkeng
