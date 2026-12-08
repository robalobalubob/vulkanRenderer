// Differential test: load each glTF file with our parser (vkeng::gltf) and with
// cgltf (a widely used C parser), describe both results the same way, and
// compare. Any difference is a bug in one of them, most likely ours.
//
// Usage: gltf_oracle_test <file.gltf|file.glb> [...]
// Exit code: number of files that differ or fail to load.
//
// What is compared, element by element:
//   counts of every top-level array and the default scene
//   accessors: count, type, component type, normalized, and every decoded value
//   images: uri or bufferView, mimeType, byte length and a hash of the bytes
//   textures, materials (all factors and texture references), primitives,
//   nodes (mesh, light, children, local transform matrix), scenes and
//   KHR_lights_punctual lights

#define CGLTF_IMPLEMENTATION
#include <cgltf.h>

#include "vulkan-engine/resources/GltfDocument.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace gltf = vkeng::gltf;

/// One line of a summary: a label (which carries strings) and numbers.
struct Entry {
    std::string label;
    std::vector<double> values;
};
using Summary = std::vector<Entry>;

static uint32_t fnv1a(const uint8_t* data, size_t size) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < size; ++i) { h ^= data[i]; h *= 16777619u; }
    return h;
}

static std::string idx(const char* what, size_t i) { return std::string(what) + "[" + std::to_string(i) + "]"; }

static const char* alphaName(int mode) { return mode == 0 ? "OPAQUE" : mode == 1 ? "MASK" : "BLEND"; }

// ============================================================================
// Our parser
// ============================================================================

// A texture reference: index, texCoord, and scale only where glTF defines one
// (normal scale, occlusion strength). Absent references record just -1, because
// the parsers fill the unused fields of a missing slot differently.
static void addRef(std::vector<double>& v, const gltf::TextureRef& r, bool hasScale) {
    if (r.index < 0) { v.insert(v.end(), {-1.0, 0.0, 0.0}); return; }
    v.insert(v.end(), {double(r.index), double(r.texCoord), hasScale ? double(r.scale) : 0.0});
}

static Summary summarizeOurs(const gltf::Document& d) {
    Summary s;
    s.push_back({"counts", {double(d.buffers.size()), double(d.bufferViews.size()), double(d.accessors.size()),
                            double(d.images.size()), double(d.textures.size()), double(d.materials.size()),
                            double(d.meshes.size()), double(d.nodes.size()), double(d.scenes.size()), double(d.scene)}});
    for (size_t i = 0; i < d.accessors.size(); ++i) {
        const auto& a = d.accessors[i];
        s.push_back({idx("accessor", i) + " " + a.type + " comp " + std::to_string(a.componentType) +
                         (a.normalized ? " normalized" : ""),
                     {double(a.count)}});
        auto floats = gltf::readFloats(d, uint32_t(i));
        Entry e{idx("accessor", i) + " data", {}};
        if (floats) e.values.assign(floats.getValue().begin(), floats.getValue().end());
        else e.label += " unreadable";
        s.push_back(std::move(e));
    }
    for (size_t i = 0; i < d.images.size(); ++i) {
        const auto& im = d.images[i];
        s.push_back({idx("image", i) + " " + (im.uri.empty() ? "(bufferView)" : im.uri.substr(0, 64)) + " " + im.mimeType,
                     {double(im.encoded.size()), double(fnv1a(im.encoded.data(), im.encoded.size()))}});
    }
    for (size_t i = 0; i < d.textures.size(); ++i) {
        s.push_back({idx("texture", i), {double(d.textures[i].source), double(d.textures[i].sampler)}});
    }
    for (size_t i = 0; i < d.materials.size(); ++i) {
        const auto& m = d.materials[i];
        Entry e{idx("material", i) + " " + m.name + " " + alphaName(int(m.alphaMode)) +
                    (m.doubleSided ? " doubleSided" : ""),
                {m.baseColorFactor.r, m.baseColorFactor.g, m.baseColorFactor.b, m.baseColorFactor.a,
                 m.metallicFactor, m.roughnessFactor, m.emissiveFactor.r, m.emissiveFactor.g, m.emissiveFactor.b,
                 m.alphaCutoff}};
        addRef(e.values, m.baseColorTexture, false);
        addRef(e.values, m.metallicRoughnessTexture, false);
        addRef(e.values, m.normalTexture, true);
        addRef(e.values, m.occlusionTexture, true);
        addRef(e.values, m.emissiveTexture, false);
        s.push_back(std::move(e));
    }
    for (size_t i = 0; i < d.meshes.size(); ++i) {
        for (size_t p = 0; p < d.meshes[i].primitives.size(); ++p) {
            const auto& pr = d.meshes[i].primitives[p];
            s.push_back({idx("mesh", i) + idx(".primitive", p),
                         {double(pr.position), double(pr.normal), double(pr.tangent), double(pr.texcoord0),
                          double(pr.color0), double(pr.indices), double(pr.material), double(pr.mode)}});
        }
    }
    for (size_t i = 0; i < d.nodes.size(); ++i) {
        const auto& n = d.nodes[i];
        Entry e{idx("node", i) + " " + n.name, {double(n.mesh), double(n.light)}};
        for (uint32_t c : n.children) e.values.push_back(c);
        s.push_back(std::move(e));
        const glm::mat4 m = n.localTransform();
        Entry t{idx("node", i) + " local transform", {}};
        for (int c = 0; c < 4; ++c) for (int r = 0; r < 4; ++r) t.values.push_back(m[c][r]);
        s.push_back(std::move(t));
    }
    for (size_t i = 0; i < d.scenes.size(); ++i) {
        Entry e{idx("scene", i) + " " + d.scenes[i].name, {}};
        for (uint32_t n : d.scenes[i].nodes) e.values.push_back(n);
        s.push_back(std::move(e));
    }
    for (size_t i = 0; i < d.lights.size(); ++i) {
        const auto& l = d.lights[i];
        const bool spot = l.type == gltf::Light::Type::Spot;
        s.push_back({idx("light", i) + " " + l.name,
                     {double(int(l.type)), l.color.r, l.color.g, l.color.b, l.intensity, l.range,
                      spot ? l.innerConeAngle : 0.0, spot ? l.outerConeAngle : 0.0}});
    }
    return s;
}

// ============================================================================
// cgltf
// ============================================================================

template <typename T>
static double indexOf(const T* p, const T* base) { return p ? double(p - base) : -1.0; }

static uint32_t glComponentType(cgltf_component_type t) {
    switch (t) {
        case cgltf_component_type_r_8: return 5120;
        case cgltf_component_type_r_8u: return 5121;
        case cgltf_component_type_r_16: return 5122;
        case cgltf_component_type_r_16u: return 5123;
        case cgltf_component_type_r_32u: return 5125;
        case cgltf_component_type_r_32f: return 5126;
        default: return 0;
    }
}

static const char* typeName(cgltf_type t) {
    static const char* names[] = {"?", "SCALAR", "VEC2", "VEC3", "VEC4", "MAT2", "MAT3", "MAT4"};
    return t < 8 ? names[t] : "?";
}

/// Image bytes, decoded by cgltf's own helpers where it has them.
static std::vector<uint8_t> cgltfImageBytes(const cgltf_image& im, const std::string& baseDir) {
    if (im.buffer_view) {
        const auto* bytes = static_cast<const uint8_t*>(im.buffer_view->buffer->data) + im.buffer_view->offset;
        return std::vector<uint8_t>(bytes, bytes + im.buffer_view->size);
    }
    if (!im.uri) return {};
    const std::string uri = im.uri;
    if (uri.rfind("data:", 0) == 0) {
        const size_t comma = uri.find(',');
        const std::string b64 = uri.substr(comma + 1);
        size_t padding = 0;
        while (padding < b64.size() && b64[b64.size() - 1 - padding] == '=') ++padding;
        const size_t size = b64.size() / 4 * 3 - padding;   // cgltf needs the decoded size up front
        void* out = nullptr;
        cgltf_options options = {};
        if (cgltf_load_buffer_base64(&options, size, b64.c_str(), &out) != cgltf_result_success) return {};
        std::vector<uint8_t> result(static_cast<uint8_t*>(out), static_cast<uint8_t*>(out) + size);
        free(out);
        return result;
    }
    std::vector<char> path(uri.begin(), uri.end());
    path.push_back('\0');
    cgltf_decode_uri(path.data());
    std::ifstream f(std::filesystem::u8path(baseDir) / std::filesystem::u8path(path.data()), std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

static void addRef(std::vector<double>& v, const cgltf_texture_view& r, const cgltf_data* d, bool hasScale) {
    if (!r.texture) { v.insert(v.end(), {-1.0, 0.0, 0.0}); return; }
    v.insert(v.end(), {indexOf(r.texture, d->textures), double(r.texcoord), hasScale ? double(r.scale) : 0.0});
}

static Summary summarizeCgltf(const cgltf_data* d, const std::string& baseDir) {
    Summary s;
    s.push_back({"counts", {double(d->buffers_count), double(d->buffer_views_count), double(d->accessors_count),
                            double(d->images_count), double(d->textures_count), double(d->materials_count),
                            double(d->meshes_count), double(d->nodes_count), double(d->scenes_count),
                            indexOf(d->scene, d->scenes)}});
    for (size_t i = 0; i < d->accessors_count; ++i) {
        const cgltf_accessor& a = d->accessors[i];
        s.push_back({idx("accessor", i) + " " + typeName(a.type) + " comp " +
                         std::to_string(glComponentType(a.component_type)) + (a.normalized ? " normalized" : ""),
                     {double(a.count)}});
        const size_t n = cgltf_accessor_unpack_floats(&a, nullptr, 0);
        std::vector<float> floats(n);
        cgltf_accessor_unpack_floats(&a, floats.data(), n);
        s.push_back({idx("accessor", i) + " data", std::vector<double>(floats.begin(), floats.end())});
    }
    for (size_t i = 0; i < d->images_count; ++i) {
        const cgltf_image& im = d->images[i];
        const std::vector<uint8_t> bytes = cgltfImageBytes(im, baseDir);
        const std::string uri = im.uri ? std::string(im.uri).substr(0, 64) : "(bufferView)";
        s.push_back({idx("image", i) + " " + uri + " " + (im.mime_type ? im.mime_type : ""),
                     {double(bytes.size()), double(fnv1a(bytes.data(), bytes.size()))}});
    }
    for (size_t i = 0; i < d->textures_count; ++i) {
        s.push_back({idx("texture", i),
                     {indexOf(d->textures[i].image, d->images), indexOf(d->textures[i].sampler, d->samplers)}});
    }
    for (size_t i = 0; i < d->materials_count; ++i) {
        const cgltf_material& m = d->materials[i];
        const auto& pbr = m.pbr_metallic_roughness;
        Entry e{idx("material", i) + " " + (m.name ? m.name : "") + " " + alphaName(int(m.alpha_mode)) +
                    (m.double_sided ? " doubleSided" : ""),
                {pbr.base_color_factor[0], pbr.base_color_factor[1], pbr.base_color_factor[2], pbr.base_color_factor[3],
                 pbr.metallic_factor, pbr.roughness_factor, m.emissive_factor[0], m.emissive_factor[1],
                 m.emissive_factor[2], m.alpha_cutoff}};
        addRef(e.values, pbr.base_color_texture, d, false);
        addRef(e.values, pbr.metallic_roughness_texture, d, false);
        addRef(e.values, m.normal_texture, d, true);
        addRef(e.values, m.occlusion_texture, d, true);
        addRef(e.values, m.emissive_texture, d, false);
        s.push_back(std::move(e));
    }
    for (size_t i = 0; i < d->meshes_count; ++i) {
        for (size_t p = 0; p < d->meshes[i].primitives_count; ++p) {
            const cgltf_primitive& pr = d->meshes[i].primitives[p];
            double position = -1, normal = -1, tangent = -1, texcoord0 = -1, color0 = -1;
            for (size_t a = 0; a < pr.attributes_count; ++a) {
                const cgltf_attribute& at = pr.attributes[a];
                const double ai = indexOf(at.data, d->accessors);
                if (at.type == cgltf_attribute_type_position) position = ai;
                if (at.type == cgltf_attribute_type_normal) normal = ai;
                if (at.type == cgltf_attribute_type_tangent) tangent = ai;
                if (at.type == cgltf_attribute_type_texcoord && at.index == 0) texcoord0 = ai;
                if (at.type == cgltf_attribute_type_color && at.index == 0) color0 = ai;
            }
            // cgltf's primitive enum starts with "invalid", so subtract 1 for glTF's mode
            s.push_back({idx("mesh", i) + idx(".primitive", p),
                         {position, normal, tangent, texcoord0, color0, indexOf(pr.indices, d->accessors),
                          indexOf(pr.material, d->materials), double(int(pr.type) - 1)}});
        }
    }
    for (size_t i = 0; i < d->nodes_count; ++i) {
        const cgltf_node& n = d->nodes[i];
        Entry e{idx("node", i) + " " + (n.name ? n.name : ""),
                {indexOf(n.mesh, d->meshes), indexOf(n.light, d->lights)}};
        for (size_t c = 0; c < n.children_count; ++c) e.values.push_back(indexOf(n.children[c], d->nodes));
        s.push_back(std::move(e));
        float m[16];
        cgltf_node_transform_local(&n, m);
        s.push_back({idx("node", i) + " local transform", std::vector<double>(m, m + 16)});
    }
    for (size_t i = 0; i < d->scenes_count; ++i) {
        Entry e{idx("scene", i) + " " + (d->scenes[i].name ? d->scenes[i].name : ""), {}};
        for (size_t n = 0; n < d->scenes[i].nodes_count; ++n) e.values.push_back(indexOf(d->scenes[i].nodes[n], d->nodes));
        s.push_back(std::move(e));
    }
    for (size_t i = 0; i < d->lights_count; ++i) {
        const cgltf_light& l = d->lights[i];
        // cgltf's light enum starts with "invalid", like its primitive enum
        const bool spot = l.type == cgltf_light_type_spot;
        s.push_back({idx("light", i) + " " + (l.name ? l.name : ""),
                     {double(int(l.type) - 1), l.color[0], l.color[1], l.color[2], l.intensity, l.range,
                      spot ? l.spot_inner_cone_angle : 0.0, spot ? l.spot_outer_cone_angle : 0.0}});
    }
    return s;
}

// ============================================================================
// Comparison
// ============================================================================

static bool close(double a, double b) {
    // Matrices go through different float math in the two parsers.
    return std::fabs(a - b) <= 1e-5 + 1e-5 * std::fabs(b);
}

static int compare(const Summary& ours, const Summary& theirs) {
    int differences = 0;
    auto report = [&](const std::string& text) {
        if (differences < 20) std::printf("  DIFF %s\n", text.c_str());
        ++differences;
    };
    if (ours.size() != theirs.size()) {
        report("summary length " + std::to_string(ours.size()) + " vs cgltf " + std::to_string(theirs.size()));
    }
    const size_t n = std::min(ours.size(), theirs.size());
    for (size_t i = 0; i < n; ++i) {
        const Entry& a = ours[i];
        const Entry& b = theirs[i];
        if (a.label != b.label) { report("\"" + a.label + "\" vs cgltf \"" + b.label + "\""); continue; }
        if (a.values.size() != b.values.size()) {
            report(a.label + ": " + std::to_string(a.values.size()) + " values vs cgltf " + std::to_string(b.values.size()));
            continue;
        }
        for (size_t v = 0; v < a.values.size(); ++v) {
            if (!close(a.values[v], b.values[v])) {
                char buf[256];
                std::snprintf(buf, sizeof buf, "%s: value %zu is %.9g, cgltf %.9g", a.label.c_str(), v, a.values[v],
                              b.values[v]);
                report(buf);
                break;   // one report per entry is enough
            }
        }
    }
    if (differences > 20) std::printf("  ... %d differences in all\n", differences);
    return differences;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: gltf_oracle_test <file.gltf|file.glb> [...]\n");
        return 1;
    }
    int failedFiles = 0;
    for (int f = 1; f < argc; ++f) {
        const std::string path = argv[f];
        std::printf("%s\n", path.c_str());

        auto ours = gltf::loadFile(path);
        if (!ours) {
            std::printf("  FAIL our parser: %s\n", ours.getError().message.c_str());
            ++failedFiles;
            continue;
        }

        cgltf_options options = {};
        cgltf_data* data = nullptr;
        cgltf_result r = cgltf_parse_file(&options, path.c_str(), &data);
        if (r == cgltf_result_success) r = cgltf_load_buffers(&options, data, path.c_str());
        if (r == cgltf_result_success) r = cgltf_validate(data);
        if (r != cgltf_result_success) {
            std::printf("  FAIL cgltf rejected the file (result %d)\n", int(r));
            cgltf_free(data);
            ++failedFiles;
            continue;
        }

        const std::string baseDir = std::filesystem::u8path(path).parent_path().u8string();
        const Summary a = summarizeOurs(ours.getValue());
        const Summary b = summarizeCgltf(data, baseDir);
        cgltf_free(data);

        size_t values = 0;
        for (const auto& e : a) values += e.values.size();
        const int differences = compare(a, b);
        if (differences == 0) {
            std::printf("  match: %zu entries, %zu values\n", a.size(), values);
        } else {
            ++failedFiles;
        }
        for (const auto& w : ours.getValue().warnings) std::printf("  note: %s\n", w.c_str());
    }
    return failedFiles;
}
