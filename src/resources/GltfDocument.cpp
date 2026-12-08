#include "vulkan-engine/resources/GltfDocument.hpp"
#include "vulkan-engine/resources/Json.hpp"

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <stdexcept>

namespace vkeng {
namespace gltf {

glm::mat4 Node::localTransform() const {
    if (hasMatrix) return matrix;
    // Scale first, then rotate, then translate: M = T * R * S.
    return glm::translate(glm::mat4(1.0f), translation) * glm::mat4_cast(rotation) *
           glm::scale(glm::mat4(1.0f), scale);
}

// ============================================================================
// Base64 and URIs
// ============================================================================

bool decodeBase64(const std::string& text, std::vector<uint8_t>& out) {
    out.clear();
    out.reserve(text.size() / 4 * 3);
    uint32_t bits = 0;
    int bitCount = 0;
    size_t padding = 0;
    for (const char c : text) {
        int value;
        if (c >= 'A' && c <= 'Z') value = c - 'A';
        else if (c >= 'a' && c <= 'z') value = c - 'a' + 26;
        else if (c >= '0' && c <= '9') value = c - '0' + 52;
        else if (c == '+') value = 62;
        else if (c == '/') value = 63;
        else if (c == '=') { ++padding; continue; }
        else return false;
        if (padding > 0) return false;   // data after '='
        // Each character carries 6 bits; every time 8 have collected, emit a byte.
        bits = (bits << 6) | static_cast<uint32_t>(value);
        bitCount += 6;
        if (bitCount >= 8) {
            bitCount -= 8;
            out.push_back(static_cast<uint8_t>((bits >> bitCount) & 0xFF));
        }
    }
    return padding <= 2;
}

namespace {

struct LoadError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

[[noreturn]] void fail(const std::string& where, const std::string& msg) {
    throw LoadError(where + ": " + msg);
}

std::string percentDecode(const std::string& uri) {
    std::string out;
    for (size_t i = 0; i < uri.size(); ++i) {
        if (uri[i] == '%' && i + 2 < uri.size() && std::isxdigit(static_cast<unsigned char>(uri[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(uri[i + 2]))) {
            out += static_cast<char>(std::stoi(uri.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            out += uri[i];
        }
    }
    return out;
}

std::vector<uint8_t> readFileBytes(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw LoadError("cannot open " + path.string());
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

/// Resolves a buffer or image URI: a base64 data URI or a file next to the glTF.
std::vector<uint8_t> loadUri(const std::string& uri, const std::string& baseDir, const std::string& where) {
    if (uri.rfind("data:", 0) == 0) {
        // data:[<mediatype>];base64,<data>
        const size_t comma = uri.find(',');
        if (comma == std::string::npos || uri.substr(0, comma).find(";base64") == std::string::npos) {
            fail(where, "only base64 data URIs are supported");
        }
        std::vector<uint8_t> bytes;
        if (!decodeBase64(uri.substr(comma + 1), bytes)) fail(where, "invalid base64 in data URI");
        return bytes;
    }
    if (uri.find("://") != std::string::npos) fail(where, "URLs are not supported: " + uri);
    try {
        return readFileBytes(std::filesystem::u8path(baseDir) / std::filesystem::u8path(percentDecode(uri)));
    } catch (const LoadError& e) {
        fail(where, e.what());
    }
}

// ============================================================================
// JSON field helpers. Each takes `where` (e.g. "accessors[3]") for messages.
// ============================================================================

using json::Value;

const Value* getObject(const Value& obj, const char* key, const std::string& where) {
    const Value* v = obj.find(key);
    if (v && !v->isObject()) fail(where, std::string("\"") + key + "\" must be an object");
    return v;
}

const Value* getArray(const Value& obj, const char* key, const std::string& where) {
    const Value* v = obj.find(key);
    if (v && !v->isArray()) fail(where, std::string("\"") + key + "\" must be an array");
    return v;
}

double getNumber(const Value& obj, const char* key, const std::string& where, double fallback) {
    const Value* v = obj.find(key);
    if (!v) return fallback;
    if (!v->isNumber()) fail(where, std::string("\"") + key + "\" must be a number");
    return v->asNumber();
}

/// A non-negative integer (glTF indices, counts, offsets), or `fallback` if absent.
int64_t getInt(const Value& obj, const char* key, const std::string& where, int64_t fallback) {
    const Value* v = obj.find(key);
    if (!v) return fallback;
    const double d = v->isNumber() ? v->asNumber() : -1.0;
    if (d < 0.0 || std::floor(d) != d || d > 4294967295.0) {
        fail(where, std::string("\"") + key + "\" must be a non-negative integer");
    }
    return static_cast<int64_t>(d);
}

int64_t requireInt(const Value& obj, const char* key, const std::string& where) {
    if (!obj.find(key)) fail(where, std::string("missing required \"") + key + "\"");
    return getInt(obj, key, where, 0);
}

bool getBool(const Value& obj, const char* key, const std::string& where, bool fallback) {
    const Value* v = obj.find(key);
    if (!v) return fallback;
    if (!v->isBool()) fail(where, std::string("\"") + key + "\" must be true or false");
    return v->asBool();
}

std::string getString(const Value& obj, const char* key, const std::string& where) {
    const Value* v = obj.find(key);
    if (!v) return {};
    if (!v->isString()) fail(where, std::string("\"") + key + "\" must be a string");
    return v->asString();
}

/// Reads exactly n numbers into out; leaves out unchanged if the key is absent.
void getFloats(const Value& obj, const char* key, const std::string& where, float* out, size_t n) {
    const Value* v = getArray(obj, key, where);
    if (!v) return;
    if (v->size() != n) fail(where, std::string("\"") + key + "\" must have " + std::to_string(n) + " numbers");
    for (size_t i = 0; i < n; ++i) {
        if (!v->items()[i].isNumber()) fail(where, std::string("\"") + key + "\" must hold numbers");
        out[i] = static_cast<float>(v->items()[i].asNumber());
    }
}

/// Checks an index into a top-level array.
int32_t checkIndex(int64_t index, size_t size, const std::string& where, const char* what) {
    if (index >= static_cast<int64_t>(size)) {
        fail(where, std::string(what) + " index " + std::to_string(index) + " out of range (" +
                        std::to_string(size) + " defined)");
    }
    return static_cast<int32_t>(index);
}

/// The top-level array `key`, or an empty list.
std::vector<const Value*> topLevel(const Value& root, const char* key) {
    std::vector<const Value*> out;
    const Value* arr = getArray(root, key, "glTF");
    if (!arr) return out;
    for (size_t i = 0; i < arr->size(); ++i) {
        const Value& item = arr->items()[i];
        if (!item.isObject()) fail(std::string(key) + "[" + std::to_string(i) + "]", "must be an object");
        out.push_back(&item);
    }
    return out;
}

uint32_t componentSize(uint32_t componentType) {
    switch (componentType) {
        case kByte: case kUnsignedByte: return 1;
        case kShort: case kUnsignedShort: return 2;
        case kUnsignedInt: case kFloat: return 4;
        default: return 0;
    }
}

uint32_t componentsForType(const std::string& type) {
    if (type == "SCALAR") return 1;
    if (type == "VEC2") return 2;
    if (type == "VEC3") return 3;
    if (type == "VEC4") return 4;
    if (type == "MAT2") return 4;
    if (type == "MAT3") return 9;
    if (type == "MAT4") return 16;
    return 0;
}

/// Bytes one element occupies. Matrix columns are padded to 4-byte boundaries.
size_t elementSize(const Accessor& a) {
    const uint32_t cs = componentSize(a.componentType);
    if (a.type == "MAT2" && cs == 1) return 8;    // 2 columns of 2 bytes, each padded to 4
    if (a.type == "MAT3" && cs == 1) return 12;   // 3 columns of 3 bytes, padded to 4
    if (a.type == "MAT3" && cs == 2) return 24;   // 3 columns of 6 bytes, padded to 8
    return static_cast<size_t>(cs) * a.components;
}

TextureRef parseTextureRef(const Value& parent, const char* key, const std::string& where, size_t textureCount,
                           const char* scaleKey) {
    TextureRef ref;
    const Value* info = getObject(parent, key, where);
    if (!info) return ref;
    const std::string here = where + "." + key;
    ref.index = checkIndex(requireInt(*info, "index", here), textureCount, here, "texture");
    ref.texCoord = static_cast<uint32_t>(getInt(*info, "texCoord", here, 0));
    if (scaleKey) ref.scale = static_cast<float>(getNumber(*info, scaleKey, here, 1.0));
    return ref;
}

// ============================================================================
// Document parsing
// ============================================================================

void addWarning(Document& doc, const std::string& text) {
    if (std::find(doc.warnings.begin(), doc.warnings.end(), text) == doc.warnings.end()) {
        doc.warnings.push_back(text);
    }
}

Document parseDocument(const Value& root, const std::vector<uint8_t>* glbBin, const std::string& baseDir) {
    if (!root.isObject()) fail("glTF", "the root must be an object");
    Document doc;

    // ---- asset ----------------------------------------------------------------
    const Value* asset = getObject(root, "asset", "glTF");
    if (!asset) fail("glTF", "missing required \"asset\"");
    const std::string version = getString(*asset, "version", "asset");
    if (version.rfind("2.", 0) != 0) fail("asset", "version \"" + version + "\" is not glTF 2.x");
    doc.generator = getString(*asset, "generator", "asset");

    // ---- extensions -----------------------------------------------------------
    // A required extension changes how data must be read (Draco, KTX2, ...);
    // loading anyway would draw garbage, so refuse. Used ones are optional.
    if (const Value* req = getArray(root, "extensionsRequired", "glTF"); req && req->size() > 0) {
        std::string names;
        for (const auto& e : req->items()) names += (names.empty() ? "" : ", ") + (e.isString() ? e.asString() : "?");
        fail("glTF", "requires unsupported extension(s): " + names);
    }
    if (const Value* used = getArray(root, "extensionsUsed", "glTF")) {
        for (const auto& e : used->items()) {
            if (e.isString()) doc.extensionsUsed.push_back(e.asString());
        }
    }
    for (const char* ignored : {"animations", "skins", "cameras"}) {
        const Value* v = root.find(ignored);
        if (v && v->isArray() && v->size() > 0) addWarning(doc, std::string(ignored) + " ignored");
    }

    // ---- KHR_lights_punctual ----------------------------------------------------
    // Lights live in the root's extensions; nodes refer to them by index.
    if (const Value* ext = getObject(root, "extensions", "glTF")) {
        if (const Value* klp = getObject(*ext, "KHR_lights_punctual", "extensions")) {
            if (const Value* lights = getArray(*klp, "lights", "KHR_lights_punctual")) {
                for (size_t i = 0; i < lights->size(); ++i) {
                    const std::string where = "KHR_lights_punctual.lights[" + std::to_string(i) + "]";
                    const Value& lv = lights->items()[i];
                    if (!lv.isObject()) fail(where, "must be an object");
                    Light light;
                    light.name = getString(lv, "name", where);
                    const std::string type = getString(lv, "type", where);
                    if (type == "directional") light.type = Light::Type::Directional;
                    else if (type == "point") light.type = Light::Type::Point;
                    else if (type == "spot") light.type = Light::Type::Spot;
                    else fail(where, type.empty() ? "missing required \"type\"" : "unknown type \"" + type + "\"");
                    getFloats(lv, "color", where, &light.color.x, 3);
                    light.intensity = static_cast<float>(getNumber(lv, "intensity", where, 1.0));
                    if (light.intensity < 0.0f) fail(where, "\"intensity\" must not be negative");
                    light.range = static_cast<float>(getNumber(lv, "range", where, 0.0));
                    if (lv.find("range") && light.range <= 0.0f) fail(where, "\"range\" must be positive");
                    if (light.type == Light::Type::Spot) {
                        const Value* spot = getObject(lv, "spot", where);
                        if (!spot) fail(where, "a spot light needs a \"spot\" object");
                        light.innerConeAngle = static_cast<float>(getNumber(*spot, "innerConeAngle", where + ".spot", 0.0));
                        light.outerConeAngle = static_cast<float>(getNumber(*spot, "outerConeAngle", where + ".spot", 0.7853981634));
                        // The spec: 0 <= inner < outer <= pi/2
                        if (light.innerConeAngle < 0.0f || light.innerConeAngle >= light.outerConeAngle ||
                            light.outerConeAngle > 1.5707963268f) {
                            fail(where + ".spot", "cone angles must satisfy 0 <= inner < outer <= pi/2");
                        }
                    }
                    doc.lights.push_back(std::move(light));
                }
            }
        }
    }

    // ---- buffers --------------------------------------------------------------
    const auto buffers = topLevel(root, "buffers");
    for (size_t i = 0; i < buffers.size(); ++i) {
        const std::string where = "buffers[" + std::to_string(i) + "]";
        Buffer buffer;
        buffer.byteLength = static_cast<size_t>(requireInt(*buffers[i], "byteLength", where));
        const std::string uri = getString(*buffers[i], "uri", where);
        if (!uri.empty()) {
            buffer.data = loadUri(uri, baseDir, where);
        } else if (i == 0 && glbBin) {
            buffer.data = *glbBin;   // a .glb's first buffer is its BIN chunk
        } else {
            fail(where, "has no uri and is not a .glb's BIN chunk");
        }
        if (buffer.data.size() < buffer.byteLength) {
            fail(where, "holds " + std::to_string(buffer.data.size()) + " bytes, byteLength says " +
                            std::to_string(buffer.byteLength));
        }
        doc.buffers.push_back(std::move(buffer));
    }

    // ---- bufferViews ----------------------------------------------------------
    const auto views = topLevel(root, "bufferViews");
    for (size_t i = 0; i < views.size(); ++i) {
        const std::string where = "bufferViews[" + std::to_string(i) + "]";
        BufferView view;
        view.buffer = static_cast<uint32_t>(checkIndex(requireInt(*views[i], "buffer", where), doc.buffers.size(), where, "buffer"));
        view.byteOffset = static_cast<size_t>(getInt(*views[i], "byteOffset", where, 0));
        view.byteLength = static_cast<size_t>(requireInt(*views[i], "byteLength", where));
        view.byteStride = static_cast<uint32_t>(getInt(*views[i], "byteStride", where, 0));
        if (view.byteStride != 0 && (view.byteStride < 4 || view.byteStride > 252 || view.byteStride % 4 != 0)) {
            fail(where, "byteStride must be a multiple of 4 between 4 and 252");
        }
        if (view.byteOffset + view.byteLength > doc.buffers[view.buffer].byteLength) {
            fail(where, "range runs past the end of its buffer");
        }
        doc.bufferViews.push_back(view);
    }

    // ---- accessors ------------------------------------------------------------
    const auto accessors = topLevel(root, "accessors");
    for (size_t i = 0; i < accessors.size(); ++i) {
        const std::string where = "accessors[" + std::to_string(i) + "]";
        const Value& a = *accessors[i];
        if (a.find("sparse")) fail(where, "sparse accessors are not supported");
        Accessor acc;
        if (a.find("bufferView")) {
            acc.bufferView = checkIndex(getInt(a, "bufferView", where, 0), doc.bufferViews.size(), where, "bufferView");
        }
        acc.byteOffset = static_cast<size_t>(getInt(a, "byteOffset", where, 0));
        acc.componentType = static_cast<uint32_t>(requireInt(a, "componentType", where));
        if (componentSize(acc.componentType) == 0) {
            fail(where, "invalid componentType " + std::to_string(acc.componentType));
        }
        acc.normalized = getBool(a, "normalized", where, false);
        if (acc.normalized && (acc.componentType == kFloat || acc.componentType == kUnsignedInt)) {
            fail(where, "only byte and short accessors can be normalized");
        }
        acc.count = static_cast<size_t>(requireInt(a, "count", where));
        if (acc.count == 0) fail(where, "count must be at least 1");
        acc.type = getString(a, "type", where);
        acc.components = componentsForType(acc.type);
        if (acc.components == 0) fail(where, "invalid type \"" + acc.type + "\"");

        if (acc.bufferView >= 0) {
            const BufferView& view = doc.bufferViews[acc.bufferView];
            const size_t elem = elementSize(acc);
            const size_t stride = view.byteStride ? view.byteStride : elem;
            if (stride < elem) fail(where, "byteStride is smaller than one element");
            const uint32_t cs = componentSize(acc.componentType);
            if ((view.byteOffset + acc.byteOffset) % cs != 0) {
                fail(where, "data is not aligned to its component size");
            }
            // The last element must end inside the bufferView.
            if (acc.byteOffset + stride * (acc.count - 1) + elem > view.byteLength) {
                fail(where, "elements run past the end of bufferView " + std::to_string(acc.bufferView));
            }
        }
        doc.accessors.push_back(acc);
    }

    // ---- images ---------------------------------------------------------------
    const auto images = topLevel(root, "images");
    for (size_t i = 0; i < images.size(); ++i) {
        const std::string where = "images[" + std::to_string(i) + "]";
        const Value& im = *images[i];
        Image image;
        image.name = getString(im, "name", where);
        image.uri = getString(im, "uri", where);
        image.mimeType = getString(im, "mimeType", where);
        if (!image.uri.empty()) {
            image.encoded = loadUri(image.uri, baseDir, where);
        } else if (im.find("bufferView")) {
            const auto viewIndex = checkIndex(getInt(im, "bufferView", where, 0), doc.bufferViews.size(), where, "bufferView");
            if (image.mimeType.empty()) fail(where, "an image in a bufferView needs a mimeType");
            const BufferView& view = doc.bufferViews[viewIndex];
            const auto& data = doc.buffers[view.buffer].data;
            image.encoded.assign(data.begin() + view.byteOffset, data.begin() + view.byteOffset + view.byteLength);
        } else {
            fail(where, "has neither a uri nor a bufferView");
        }
        doc.images.push_back(std::move(image));
    }

    // ---- samplers and textures ------------------------------------------------
    // Sampler settings are not used yet (the renderer always repeats, which is
    // glTF's default); they are only counted so texture.sampler can be checked.
    const size_t samplerCount = topLevel(root, "samplers").size();
    const auto textures = topLevel(root, "textures");
    for (size_t i = 0; i < textures.size(); ++i) {
        const std::string where = "textures[" + std::to_string(i) + "]";
        Texture tex;
        if (textures[i]->find("source")) {
            tex.source = checkIndex(getInt(*textures[i], "source", where, 0), doc.images.size(), where, "image");
        }
        if (textures[i]->find("sampler")) {
            tex.sampler = checkIndex(getInt(*textures[i], "sampler", where, 0), samplerCount, where, "sampler");
        }
        doc.textures.push_back(tex);
    }

    // ---- materials ------------------------------------------------------------
    const auto materials = topLevel(root, "materials");
    for (size_t i = 0; i < materials.size(); ++i) {
        const std::string where = "materials[" + std::to_string(i) + "]";
        const Value& m = *materials[i];
        Material mat;
        mat.name = getString(m, "name", where);
        if (const Value* pbr = getObject(m, "pbrMetallicRoughness", where)) {
            const std::string here = where + ".pbrMetallicRoughness";
            getFloats(*pbr, "baseColorFactor", here, &mat.baseColorFactor.x, 4);
            mat.baseColorTexture = parseTextureRef(*pbr, "baseColorTexture", here, doc.textures.size(), nullptr);
            mat.metallicFactor = static_cast<float>(getNumber(*pbr, "metallicFactor", here, 1.0));
            mat.roughnessFactor = static_cast<float>(getNumber(*pbr, "roughnessFactor", here, 1.0));
            mat.metallicRoughnessTexture =
                parseTextureRef(*pbr, "metallicRoughnessTexture", here, doc.textures.size(), nullptr);
        }
        mat.normalTexture = parseTextureRef(m, "normalTexture", where, doc.textures.size(), "scale");
        mat.occlusionTexture = parseTextureRef(m, "occlusionTexture", where, doc.textures.size(), "strength");
        mat.emissiveTexture = parseTextureRef(m, "emissiveTexture", where, doc.textures.size(), nullptr);
        getFloats(m, "emissiveFactor", where, &mat.emissiveFactor.x, 3);
        const std::string alphaMode = getString(m, "alphaMode", where);
        if (alphaMode.empty() || alphaMode == "OPAQUE") mat.alphaMode = AlphaMode::Opaque;
        else if (alphaMode == "MASK") mat.alphaMode = AlphaMode::Mask;
        else if (alphaMode == "BLEND") mat.alphaMode = AlphaMode::Blend;
        else fail(where, "invalid alphaMode \"" + alphaMode + "\"");
        mat.alphaCutoff = static_cast<float>(getNumber(m, "alphaCutoff", where, 0.5));
        mat.doubleSided = getBool(m, "doubleSided", where, false);
        doc.materials.push_back(mat);
    }

    // ---- meshes ---------------------------------------------------------------
    const auto meshes = topLevel(root, "meshes");
    for (size_t i = 0; i < meshes.size(); ++i) {
        const std::string where = "meshes[" + std::to_string(i) + "]";
        Mesh mesh;
        mesh.name = getString(*meshes[i], "name", where);
        const Value* prims = getArray(*meshes[i], "primitives", where);
        if (!prims || prims->size() == 0) fail(where, "needs at least one primitive");
        for (size_t p = 0; p < prims->size(); ++p) {
            const std::string here = where + ".primitives[" + std::to_string(p) + "]";
            const Value& pv = prims->items()[p];
            if (!pv.isObject()) fail(here, "must be an object");
            const Value* attrs = getObject(pv, "attributes", here);
            if (!attrs) fail(here, "missing required \"attributes\"");
            Primitive prim;
            auto attribute = [&](const char* name) -> int32_t {
                if (!attrs->find(name)) return -1;
                return checkIndex(getInt(*attrs, name, here, 0), doc.accessors.size(), here, "accessor");
            };
            prim.position = attribute("POSITION");
            prim.normal = attribute("NORMAL");
            prim.tangent = attribute("TANGENT");
            prim.texcoord0 = attribute("TEXCOORD_0");
            prim.color0 = attribute("COLOR_0");
            for (const auto& key : attrs->keys()) {   // every attribute, used or not, must be a valid index
                checkIndex(getInt(*attrs, key.c_str(), here, 0), doc.accessors.size(), here, "accessor");
            }
            if (pv.find("indices")) {
                prim.indices = checkIndex(getInt(pv, "indices", here, 0), doc.accessors.size(), here, "accessor");
            }
            if (pv.find("material")) {
                prim.material = checkIndex(getInt(pv, "material", here, 0), doc.materials.size(), here, "material");
            }
            prim.mode = static_cast<uint32_t>(getInt(pv, "mode", here, kTriangles));
            if (prim.mode > kTriangleFan) fail(here, "invalid mode " + std::to_string(prim.mode));
            if (pv.find("targets")) addWarning(doc, "morph targets ignored");
            mesh.primitives.push_back(prim);
        }
        doc.meshes.push_back(std::move(mesh));
    }

    // ---- nodes ----------------------------------------------------------------
    const auto nodes = topLevel(root, "nodes");
    for (size_t i = 0; i < nodes.size(); ++i) {
        const std::string where = "nodes[" + std::to_string(i) + "]";
        const Value& nv = *nodes[i];
        Node node;
        node.name = getString(nv, "name", where);
        if (nv.find("mesh")) node.mesh = checkIndex(getInt(nv, "mesh", where, 0), doc.meshes.size(), where, "mesh");
        if (const Value* children = getArray(nv, "children", where)) {
            for (size_t c = 0; c < children->size(); ++c) {
                const Value& cv = children->items()[c];
                const double d = cv.isNumber() ? cv.asNumber() : -1.0;
                if (d < 0.0 || std::floor(d) != d) fail(where, "children must be node indices");
                node.children.push_back(static_cast<uint32_t>(checkIndex(static_cast<int64_t>(d), nodes.size(), where, "node")));
            }
        }
        if (nv.find("matrix")) {
            if (nv.find("translation") || nv.find("rotation") || nv.find("scale")) {
                fail(where, "has both a matrix and translation/rotation/scale");
            }
            float m[16];
            getFloats(nv, "matrix", where, m, 16);
            node.matrix = glm::make_mat4(m);   // column-major, like the file
            node.hasMatrix = true;
        }
        getFloats(nv, "translation", where, &node.translation.x, 3);
        float q[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        getFloats(nv, "rotation", where, q, 4);
        node.rotation = glm::quat(q[3], q[0], q[1], q[2]);
        getFloats(nv, "scale", where, &node.scale.x, 3);
        if (const Value* ext = getObject(nv, "extensions", where)) {
            if (const Value* klp = getObject(*ext, "KHR_lights_punctual", where + ".extensions")) {
                node.light = checkIndex(requireInt(*klp, "light", where + ".KHR_lights_punctual"), doc.lights.size(),
                                        where, "KHR_lights_punctual light");
            }
        }
        if (nv.find("skin")) addWarning(doc, "skins ignored");
        if (nv.find("camera")) addWarning(doc, "cameras ignored");
        doc.nodes.push_back(std::move(node));
    }

    // The node graph must be a set of disjoint trees: at most one parent per
    // node, and no cycles. The scene loader recurses, so check before trusting it.
    std::vector<int> parentCount(doc.nodes.size(), 0);
    for (size_t i = 0; i < doc.nodes.size(); ++i) {
        for (uint32_t c : doc.nodes[i].children) {
            if (c == i) fail("nodes[" + std::to_string(i) + "]", "is its own child");
            if (++parentCount[c] > 1) fail("nodes[" + std::to_string(c) + "]", "has more than one parent");
        }
    }
    std::vector<bool> reached(doc.nodes.size(), false);
    std::function<void(uint32_t)> visit = [&](uint32_t n) {
        reached[n] = true;
        for (uint32_t c : doc.nodes[n].children) visit(c);
    };
    for (size_t i = 0; i < doc.nodes.size(); ++i) {
        if (parentCount[i] == 0) visit(static_cast<uint32_t>(i));
    }
    for (size_t i = 0; i < doc.nodes.size(); ++i) {
        if (!reached[i]) fail("nodes[" + std::to_string(i) + "]", "is part of a cycle");
    }

    // ---- scenes ---------------------------------------------------------------
    const auto scenes = topLevel(root, "scenes");
    for (size_t i = 0; i < scenes.size(); ++i) {
        const std::string where = "scenes[" + std::to_string(i) + "]";
        Scene scene;
        scene.name = getString(*scenes[i], "name", where);
        if (const Value* list = getArray(*scenes[i], "nodes", where)) {
            for (const auto& nv : list->items()) {
                const double d = nv.isNumber() ? nv.asNumber() : -1.0;
                if (d < 0.0 || std::floor(d) != d) fail(where, "nodes must be node indices");
                const auto n = checkIndex(static_cast<int64_t>(d), doc.nodes.size(), where, "node");
                if (parentCount[n] != 0) fail(where, "node " + std::to_string(n) + " is not a root node");
                scene.nodes.push_back(static_cast<uint32_t>(n));
            }
        }
        doc.scenes.push_back(std::move(scene));
    }
    if (root.find("scene")) doc.scene = checkIndex(getInt(root, "scene", "glTF", 0), doc.scenes.size(), "glTF", "scene");

    return doc;
}

uint32_t readU32(const std::vector<uint8_t>& bytes, size_t offset) {
    uint32_t v;
    std::memcpy(&v, bytes.data() + offset, 4);   // glTF is little-endian, like x86 and ARM
    return v;
}

} // namespace

// ============================================================================
// Entry points
// ============================================================================

Result<Document> loadFromMemory(const std::vector<uint8_t>& bytes, const std::string& baseDir) {
    try {
        std::string_view jsonText;
        std::vector<uint8_t> bin;
        bool hasBin = false;

        // A .glb starts with the magic "glTF"; anything else is treated as JSON.
        constexpr uint32_t kGlbMagic = 0x46546C67;   // "glTF" read as a little-endian u32
        constexpr uint32_t kChunkJson = 0x4E4F534A;  // "JSON"
        constexpr uint32_t kChunkBin = 0x004E4942;   // "BIN\0"
        if (bytes.size() >= 4 && readU32(bytes, 0) == kGlbMagic) {
            // Header: magic, version, total length. Then chunks: length, type, data.
            if (bytes.size() < 20) fail("glb", "file too short for a header and a chunk");
            if (readU32(bytes, 4) != 2) fail("glb", "container version " + std::to_string(readU32(bytes, 4)) + " is not 2");
            const size_t total = readU32(bytes, 8);
            if (total > bytes.size()) fail("glb", "header length is larger than the file");
            const size_t jsonLength = readU32(bytes, 12);
            if (readU32(bytes, 16) != kChunkJson) fail("glb", "first chunk is not JSON");
            if (20 + jsonLength > total) fail("glb", "JSON chunk runs past the end of the file");
            jsonText = std::string_view(reinterpret_cast<const char*>(bytes.data()) + 20, jsonLength);
            const size_t next = 20 + jsonLength;
            if (next + 8 <= total) {
                const size_t binLength = readU32(bytes, next);
                if (readU32(bytes, next + 4) == kChunkBin) {
                    if (next + 8 + binLength > total) fail("glb", "BIN chunk runs past the end of the file");
                    bin.assign(bytes.begin() + next + 8, bytes.begin() + next + 8 + binLength);
                    hasBin = true;
                }
            }
        } else {
            jsonText = std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        }

        auto parsed = json::parse(jsonText);
        if (!parsed) return Result<Document>(parsed.getError());
        return Result<Document>(parseDocument(parsed.getValue(), hasBin ? &bin : nullptr, baseDir));
    } catch (const LoadError& e) {
        return Result<Document>(Error(std::string("glTF: ") + e.what()));
    }
}

Result<Document> loadFile(const std::string& path) {
    std::vector<uint8_t> bytes;
    try {
        bytes = readFileBytes(std::filesystem::u8path(path));
    } catch (const LoadError& e) {
        return Result<Document>(Error(std::string("glTF: ") + e.what()));
    }
    const std::string baseDir = std::filesystem::u8path(path).parent_path().u8string();
    return loadFromMemory(bytes, baseDir);
}

// ============================================================================
// Accessor reading
// ============================================================================

namespace {

/// Reads component j of element i, converting to float as the spec says.
float readComponent(const uint8_t* p, uint32_t componentType, bool normalized) {
    switch (componentType) {
        case kFloat: { float v; std::memcpy(&v, p, 4); return v; }
        case kUnsignedByte: { const uint8_t v = *p; return normalized ? v / 255.0f : v; }
        case kByte: { int8_t v; std::memcpy(&v, p, 1); return normalized ? std::max(v / 127.0f, -1.0f) : v; }
        case kUnsignedShort: { uint16_t v; std::memcpy(&v, p, 2); return normalized ? v / 65535.0f : v; }
        case kShort: { int16_t v; std::memcpy(&v, p, 2); return normalized ? std::max(v / 32767.0f, -1.0f) : v; }
        case kUnsignedInt: { uint32_t v; std::memcpy(&v, p, 4); return static_cast<float>(v); }
        default: return 0.0f;
    }
}

} // namespace

Result<std::vector<float>> readFloats(const Document& doc, uint32_t accessorIndex) {
    if (accessorIndex >= doc.accessors.size()) {
        return Result<std::vector<float>>(Error("glTF: accessor index out of range"));
    }
    const Accessor& a = doc.accessors[accessorIndex];
    std::vector<float> out(a.count * a.components, 0.0f);
    if (a.bufferView < 0) return Result<std::vector<float>>(std::move(out));   // all zeros
    if (a.components > 4 && componentSize(a.componentType) < 4) {
        return Result<std::vector<float>>(Error("glTF: padded matrix accessors are not supported"));
    }

    const BufferView& view = doc.bufferViews[a.bufferView];
    const uint8_t* base = doc.buffers[view.buffer].data.data() + view.byteOffset + a.byteOffset;
    const size_t cs = componentSize(a.componentType);
    const size_t stride = view.byteStride ? view.byteStride : elementSize(a);
    for (size_t i = 0; i < a.count; ++i) {
        for (uint32_t j = 0; j < a.components; ++j) {
            out[i * a.components + j] = readComponent(base + i * stride + j * cs, a.componentType, a.normalized);
        }
    }
    return Result<std::vector<float>>(std::move(out));
}

Result<std::vector<uint32_t>> readIndices(const Document& doc, uint32_t accessorIndex) {
    if (accessorIndex >= doc.accessors.size()) {
        return Result<std::vector<uint32_t>>(Error("glTF: accessor index out of range"));
    }
    const Accessor& a = doc.accessors[accessorIndex];
    if (a.components != 1 || a.normalized ||
        (a.componentType != kUnsignedByte && a.componentType != kUnsignedShort && a.componentType != kUnsignedInt)) {
        return Result<std::vector<uint32_t>>(
            Error("glTF: accessor " + std::to_string(accessorIndex) + " is not an index accessor"));
    }
    std::vector<uint32_t> out(a.count, 0);
    if (a.bufferView < 0) return Result<std::vector<uint32_t>>(std::move(out));

    const BufferView& view = doc.bufferViews[a.bufferView];
    const uint8_t* base = doc.buffers[view.buffer].data.data() + view.byteOffset + a.byteOffset;
    const size_t cs = componentSize(a.componentType);
    const size_t stride = view.byteStride ? view.byteStride : cs;
    for (size_t i = 0; i < a.count; ++i) {
        const uint8_t* p = base + i * stride;
        if (cs == 1) out[i] = *p;
        else if (cs == 2) { uint16_t v; std::memcpy(&v, p, 2); out[i] = v; }
        else { std::memcpy(&out[i], p, 4); }
    }
    return Result<std::vector<uint32_t>>(std::move(out));
}

} // namespace gltf
} // namespace vkeng
