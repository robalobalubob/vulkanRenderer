// Unit tests for vkeng::gltf: base64, and files the parser must reject with a
// useful message. Valid files are covered by gltf_oracle_test, which compares
// against cgltf. Exit code: number of failed checks.

#include "vulkan-engine/resources/GltfDocument.hpp"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace gltf = vkeng::gltf;

static int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::printf("FAIL line %d: %s\n", __LINE__, #cond);              \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

static vkeng::Result<gltf::Document> load(const std::string& json) {
    return gltf::loadFromMemory(std::vector<uint8_t>(json.begin(), json.end()), "");
}

/// A buffer of 8 bytes as a data URI: floats 1.0 and 2.0.
static const std::string kBuffer =
    R"("buffers":[{"byteLength":8,"uri":"data:application/octet-stream;base64,AACAPwAAAEA="}])";

/// Checks that json is rejected and that the message mentions `fragment`.
static void bad(const std::string& json, const std::string& fragment, int line) {
    auto r = load(json);
    if (r) {
        std::printf("FAIL line %d: expected an error mentioning \"%s\"\n", line, fragment.c_str());
        ++g_failures;
    } else if (r.getError().message.find(fragment) == std::string::npos) {
        std::printf("FAIL line %d: error should mention \"%s\"\n  got: %s\n", line, fragment.c_str(),
                    r.getError().message.c_str());
        ++g_failures;
    }
}
#define BAD(json, fragment) bad(json, fragment, __LINE__)

int main() {
    // ---- base64 ------------------------------------------------------------------
    std::vector<uint8_t> out;
    CHECK(gltf::decodeBase64("TWFu", out) && out == std::vector<uint8_t>({'M', 'a', 'n'}));
    CHECK(gltf::decodeBase64("TWE=", out) && out == std::vector<uint8_t>({'M', 'a'}));
    CHECK(gltf::decodeBase64("TQ==", out) && out == std::vector<uint8_t>({'M'}));
    CHECK(gltf::decodeBase64("", out) && out.empty());
    CHECK(gltf::decodeBase64("+/+/", out) && out == std::vector<uint8_t>({0xFB, 0xFF, 0xBF}));
    CHECK(!gltf::decodeBase64("TW!u", out));
    CHECK(!gltf::decodeBase64("TQ==TQ==", out));   // data after padding

    // ---- A minimal valid file ------------------------------------------------------
    {
        auto r = load(R"({"asset":{"version":"2.0"},)" + kBuffer +
                      R"(,"bufferViews":[{"buffer":0,"byteLength":8}],
                         "accessors":[{"bufferView":0,"componentType":5126,"count":2,"type":"SCALAR"},
                                      {"componentType":5126,"count":3,"type":"VEC2"}]})");
        CHECK(r.isSuccess());
        if (r) {
            auto floats = gltf::readFloats(r.getValue(), 0);
            CHECK(floats && floats.getValue() == std::vector<float>({1.0f, 2.0f}));
            // An accessor without a bufferView reads as zeros
            auto zeros = gltf::readFloats(r.getValue(), 1);
            CHECK(zeros && zeros.getValue() == std::vector<float>(6, 0.0f));
            // A float accessor is not an index accessor
            CHECK(!gltf::readIndices(r.getValue(), 0));
        }
    }
    // Defaults: TRS identity, material factors per the spec
    {
        auto r = load(R"({"asset":{"version":"2.0"},"nodes":[{}],"materials":[{}]})");
        CHECK(r.isSuccess());
        if (r) {
            const auto& d = r.getValue();
            CHECK(d.nodes[0].localTransform() == glm::mat4(1.0f));
            CHECK(d.materials[0].metallicFactor == 1.0f && d.materials[0].roughnessFactor == 1.0f);
            CHECK(d.materials[0].alphaMode == gltf::AlphaMode::Opaque && d.materials[0].alphaCutoff == 0.5f);
        }
    }

    // ---- Rejected files --------------------------------------------------------------
    BAD("[]", "root must be an object");
    BAD("{}", "missing required \"asset\"");
    BAD(R"({"asset":{"version":"1.0"}})", "is not glTF 2.x");
    BAD(R"({"asset":{"version":"2.0"},"extensionsRequired":["KHR_draco_mesh_compression"]})",
        "requires unsupported extension(s): KHR_draco_mesh_compression");
    BAD(R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":9,"uri":"data:application/octet-stream;base64,AACAPwAAAEA="}]})",
        "holds 8 bytes, byteLength says 9");
    BAD(R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":1,"uri":"data:text/plain,abc"}]})",
        "only base64 data URIs");
    BAD(R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":1,"uri":"https://example.com/a.bin"}]})",
        "URLs are not supported");
    BAD(R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":1}]})", "has no uri");
    BAD(R"({"asset":{"version":"2.0"},)" + kBuffer + R"(,"bufferViews":[{"buffer":1,"byteLength":8}]})",
        "bufferViews[0]: buffer index 1 out of range");
    BAD(R"({"asset":{"version":"2.0"},)" + kBuffer + R"(,"bufferViews":[{"buffer":0,"byteOffset":4,"byteLength":8}]})",
        "past the end of its buffer");
    BAD(R"({"asset":{"version":"2.0"},)" + kBuffer + R"(,"bufferViews":[{"buffer":0,"byteLength":8,"byteStride":6}]})",
        "byteStride must be a multiple of 4");
    BAD(R"({"asset":{"version":"2.0"},)" + kBuffer + R"(,"bufferViews":[{"buffer":0,"byteLength":8}],
           "accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"SCALAR"}]})",
        "accessors[0]: elements run past the end");
    BAD(R"({"asset":{"version":"2.0"},)" + kBuffer + R"(,"bufferViews":[{"buffer":0,"byteLength":8}],
           "accessors":[{"bufferView":0,"byteOffset":2,"componentType":5126,"count":1,"type":"SCALAR"}]})",
        "not aligned");
    BAD(R"({"asset":{"version":"2.0"},"accessors":[{"componentType":5127,"count":1,"type":"SCALAR"}]})",
        "invalid componentType 5127");
    BAD(R"({"asset":{"version":"2.0"},"accessors":[{"componentType":5126,"count":1,"type":"VEC5"}]})",
        "invalid type \"VEC5\"");
    BAD(R"({"asset":{"version":"2.0"},"accessors":[{"componentType":5126,"count":1,"type":"SCALAR","normalized":true}]})",
        "only byte and short accessors can be normalized");
    BAD(R"({"asset":{"version":"2.0"},"accessors":[{"componentType":5126,"count":1,"type":"SCALAR",
           "sparse":{"count":1}}]})",
        "sparse accessors are not supported");
    BAD(R"({"asset":{"version":"2.0"},"accessors":[{"componentType":5126,"count":-1,"type":"SCALAR"}]})",
        "\"count\" must be a non-negative integer");
    BAD(R"({"asset":{"version":"2.0"},"accessors":[{"componentType":5126,"count":1.5,"type":"SCALAR"}]})",
        "\"count\" must be a non-negative integer");
    BAD(R"({"asset":{"version":"2.0"},"materials":[{"normalTexture":{"index":0}}]})",
        "materials[0].normalTexture: texture index 0 out of range");
    BAD(R"({"asset":{"version":"2.0"},"materials":[{"alphaMode":"CLIP"}]})", "invalid alphaMode");
    BAD(R"({"asset":{"version":"2.0"},"materials":[{"emissiveFactor":[1,1]}]})", "must have 3 numbers");
    BAD(R"({"asset":{"version":"2.0"},"meshes":[{"primitives":[]}]})", "needs at least one primitive");
    BAD(R"({"asset":{"version":"2.0"},"meshes":[{"primitives":[{"attributes":{"POSITION":0}}]}]})",
        "accessor index 0 out of range");
    BAD(R"({"asset":{"version":"2.0"},"nodes":[{"matrix":[1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1],"scale":[1,1,1]}]})",
        "both a matrix and");
    BAD(R"({"asset":{"version":"2.0"},"nodes":[{"children":[0]}]})", "its own child");
    BAD(R"({"asset":{"version":"2.0"},"nodes":[{"children":[2]},{"children":[2]},{}]})", "more than one parent");
    BAD(R"({"asset":{"version":"2.0"},"nodes":[{"children":[1]},{"children":[0]}]})", "part of a cycle");
    BAD(R"({"asset":{"version":"2.0"},"nodes":[{"children":[1]},{}],"scenes":[{"nodes":[1]}]})", "not a root node");
    BAD(R"({"asset":{"version":"2.0"},"scenes":[{}],"scene":1})", "scene index 1 out of range");

    // ---- .glb container ----------------------------------------------------------------
    {
        const std::string json = R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":4}]})";
        std::vector<uint8_t> glb;
        auto u32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) glb.push_back(uint8_t(v >> (8 * i))); };
        std::string padded = json;
        while (padded.size() % 4) padded += ' ';
        u32(0x46546C67); u32(2); u32(uint32_t(12 + 8 + padded.size() + 8 + 4));
        u32(uint32_t(padded.size())); u32(0x4E4F534A);
        glb.insert(glb.end(), padded.begin(), padded.end());
        u32(4); u32(0x004E4942); u32(0xDEADBEEF);
        auto r = gltf::loadFromMemory(glb, "");
        CHECK(r.isSuccess());
        if (r) CHECK(r.getValue().buffers[0].data.size() == 4 && r.getValue().buffers[0].data[0] == 0xEF);

        std::vector<uint8_t> truncated(glb.begin(), glb.end() - 6);
        auto t = gltf::loadFromMemory(truncated, "");
        CHECK(!t);
        if (!t) CHECK(t.getError().message.find("larger than the file") != std::string::npos);

        std::vector<uint8_t> v1 = glb;
        v1[4] = 1;
        auto v = gltf::loadFromMemory(v1, "");
        CHECK(!v);
        if (!v) CHECK(v.getError().message.find("version 1 is not 2") != std::string::npos);
    }

    // ---- KHR_lights_punctual ----------------------------------------------------
    {
        const std::string head = R"({"asset":{"version":"2.0"},"extensions":{"KHR_lights_punctual":{"lights":[)";
        auto r = load(head + R"({"type":"spot","spot":{}},{"type":"point"}]}},
                                "nodes":[{"extensions":{"KHR_lights_punctual":{"light":1}}},{}]})");
        CHECK(r.isSuccess());
        if (r) {
            const auto& d = r.getValue();
            CHECK(d.lights.size() == 2);
            // Spec defaults: white, intensity 1, unlimited range, cone 0 to pi/4
            CHECK(d.lights[0].type == gltf::Light::Type::Spot && d.lights[0].intensity == 1.0f &&
                  d.lights[0].range == 0.0f && d.lights[0].color == glm::vec3(1.0f));
            CHECK(d.lights[0].innerConeAngle == 0.0f && std::fabs(d.lights[0].outerConeAngle - 0.7853982f) < 1e-6f);
            CHECK(d.nodes[0].light == 1 && d.nodes[1].light == -1);
        }
        BAD(head + R"({"type":"area"}]}}})", "unknown type \"area\"");
        BAD(head + R"({"color":[1,1,1]}]}}})", "missing required \"type\"");
        BAD(head + R"({"type":"spot"}]}}})", "needs a \"spot\" object");
        BAD(head + R"({"type":"spot","spot":{"innerConeAngle":0.5,"outerConeAngle":0.5}}]}}})", "cone angles");
        BAD(head + R"({"type":"spot","spot":{"outerConeAngle":2.0}}]}}})", "cone angles");
        BAD(head + R"({"type":"point","range":0}]}}})", "\"range\" must be positive");
        BAD(head + R"({"type":"point","intensity":-1}]}}})", "must not be negative");
        BAD(head + R"({"type":"point"}]}},"nodes":[{"extensions":{"KHR_lights_punctual":{"light":1}}}]})",
            "light index 1 out of range");
        BAD(head + R"({"type":"point"}]}},"nodes":[{"extensions":{"KHR_lights_punctual":{}}}]})",
            "missing required \"light\"");
    }

    if (g_failures == 0) std::printf("gltf_tests: all checks passed\n");
    return g_failures;
}
