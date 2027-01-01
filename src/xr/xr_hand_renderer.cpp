// The player's hands in the eyes. See xr/xr_hands.hpp.

#include "xr/xr_hands.hpp"
#include "xr/xr_belt.hpp"
#include "xr/xr_fluid.hpp"
#include "xr/xr_wrist_anchor.hpp"
#include "xr/xr_wrist_map.hpp"

#include "core/logger.hpp"
#include "core/env_flag.hpp"
#include "rendering/vk_context.hpp"
#include "rendering/vk_pipeline.hpp"
#include "rendering/vk_shader.hpp"

#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <nlohmann/json.hpp>

#include <cmath>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <unordered_map>
#include <vector>

namespace wowee::xr {

namespace {

struct CuffVertex {
    glm::vec3 position, normal;
    glm::vec4 pigment;
    float u;
};

struct HandVertex {
    float position[3];
    float normal[3];
    uint8_t joints[4];
    float weights[4];
};

// Set 0, binding 0: what both eyes of a frame draw.
struct HandUniforms {
    glm::mat4 skin[2 * 25];  // each hand's joints, the left hand's first
    glm::vec4 lightDir;      // towards the ground, in the tracking space
    glm::vec4 lightColor;
    glm::vec4 ambientColor;
    glm::vec4 skinColor;
};

struct HandPush {
    glm::mat4 viewProjection;
    glm::vec4 eye;  // xyz the eye in the tracking space, w the first skin matrix of the hand drawn
};

// The model's joints are named as WebXR names them; OpenXR numbers the same
// joints in the same order, after the palm.
const std::unordered_map<std::string, uint32_t>& openXrJointByName() {
    static const std::unordered_map<std::string, uint32_t> names = [] {
        std::unordered_map<std::string, uint32_t> m;
        m["wrist"] = 1;
        const char* fingers[] = {"index-finger", "middle-finger", "ring-finger", "pinky-finger"};
        m["thumb-metacarpal"] = 2;
        m["thumb-phalanx-proximal"] = 3;
        m["thumb-phalanx-distal"] = 4;
        m["thumb-tip"] = 5;
        for (uint32_t f = 0; f < 4; ++f) {
            const std::string base = fingers[f];
            const uint32_t first = 6 + f * 5;
            m[base + "-metacarpal"] = first;
            m[base + "-phalanx-proximal"] = first + 1;
            m[base + "-phalanx-intermediate"] = first + 2;
            m[base + "-phalanx-distal"] = first + 3;
            m[base + "-tip"] = first + 4;
        }
        return m;
    }();
    return names;
}

// Just enough glTF binary to read one skinned mesh: the JSON chunk, the
// buffer chunk, and accessors into the buffer.
class Glb {
public:
    bool load(const char* path) {
        std::ifstream file(path, std::ios::binary);
        if (!file) return false;
        data_.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        if (data_.size() < 28 || std::memcmp(data_.data(), "glTF", 4) != 0) return false;
        const uint32_t jsonLength = u32(12);
        if (u32(16) != 0x4E4F534Au || jsonLength > data_.size() - 28) return false;  // "JSON"
        json_ = nlohmann::json::parse(data_.begin() + 20, data_.begin() + 20 + jsonLength, nullptr, false);
        if (json_.is_discarded()) return false;
        const size_t binHeader = 20uLL + jsonLength;
        const uint32_t binLength = u32(binHeader);
        if (u32(binHeader + 4) != 0x004E4942u || binHeader + 8 + binLength > data_.size()) return false;  // "BIN"
        bin_ = data_.data() + binHeader + 8;
        binLength_ = binLength;
        return true;
    }

    const nlohmann::json& json() const { return json_; }

    /// Element `i` of an accessor as floats or integers; false when it runs
    /// outside the buffer or has a type not read here.
    template <typename T>
    bool read(uint32_t accessor, std::vector<T>& out, uint32_t& components) const {
        const auto& a = json_.at("accessors").at(accessor);
        const std::string type = a.value("type", "");
        components = type == "SCALAR" ? 1 : type == "VEC2" ? 2 : type == "VEC3" ? 3 : type == "VEC4" ? 4
                   : type == "MAT4"   ? 16 : 0;
        const uint32_t componentType = a.value("componentType", 0u);
        const uint32_t componentSize = componentType == 5126 || componentType == 5125 ? 4
                                     : componentType == 5123 || componentType == 5122 ? 2
                                     : componentType == 5121 || componentType == 5120 ? 1 : 0;
        const uint32_t count = a.value("count", 0u);
        if (!components || !componentSize || !a.contains("bufferView")) return false;
        const auto& view = json_.at("bufferViews").at(a.at("bufferView").get<uint32_t>());
        const size_t start = view.value("byteOffset", size_t{0});
        const size_t size = view.at("byteLength").get<size_t>();
        const size_t offset = a.value("byteOffset", size_t{0});
        const size_t base = start + offset;
        const size_t stride = view.value("byteStride", size_t{components * componentSize});
        const size_t width = components * componentSize;
        if (!count || stride < width || start > binLength_ || size > binLength_ - start ||
            offset > size || width > size - offset || count - 1 > (size - offset - width) / stride) return false;
        out.resize(static_cast<size_t>(count) * components);
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t* element = bin_ + base + stride * i;
            for (uint32_t c = 0; c < components; ++c) {
                const uint8_t* p = element + c * componentSize;
                T value{};
                switch (componentType) {
                    case 5126: { float f; std::memcpy(&f, p, 4); value = static_cast<T>(f); break; }
                    case 5125: { uint32_t u; std::memcpy(&u, p, 4); value = static_cast<T>(u); break; }
                    case 5123: { uint16_t u; std::memcpy(&u, p, 2); value = static_cast<T>(u); break; }
                    case 5121: value = static_cast<T>(*p); break;
                    default: return false;
                }
                out[static_cast<size_t>(i) * components + c] = value;
            }
        }
        return true;
    }

private:
    uint32_t u32(size_t at) const {
        uint32_t v;
        std::memcpy(&v, data_.data() + at, 4);
        return v;
    }

    std::vector<uint8_t> data_;
    nlohmann::json json_;
    const uint8_t* bin_ = nullptr;
    size_t binLength_ = 0;
};

// The joint a joint hangs from: the wrist for each metacarpal, the joint
// before it along the finger otherwise. The palm hangs from nothing.
uint32_t parentJoint(uint32_t joint) {
    switch (joint) {
        case 2: case 6: case 11: case 16: case 21: return 1;
        default: return joint - 1;
    }
}

// The runtime's joints moved to the model's own bone lengths, each bone kept
// pointing where the runtime has it. A controller's stock hand is not the
// model's: its thumb, stretched over by the skin, came out half as long
// again as a real one.
void fitBones(std::array<glm::mat4, kHandJointCount>& joints, const std::array<float, kHandJointCount>& length) {
    std::array<glm::vec3, kHandJointCount> was{};
    for (uint32_t j = 0; j < kHandJointCount; ++j) was[j] = glm::vec3(joints[j][3]);
    for (uint32_t j = 2; j < kHandJointCount; ++j) {
        const uint32_t parent = parentJoint(j);
        const glm::vec3 bone = was[j] - was[parent];
        if (glm::length(bone) < 1e-5f || length[j] <= 0.0f) continue;
        joints[j][3] = glm::vec4(glm::vec3(joints[parent][3]) + glm::normalize(bone) * length[j], 1.0f);
    }
}

// Draws the four fingers in towards their metacarpals: a controller's stock
// hand spreads them like a fan, and a hand round a grip holds them together.
// What is kept of the spread, at the knuckle.
constexpr float kSpreadKept = 0.3f;
void gatherFingers(std::array<glm::mat4, kHandJointCount>& joints) {
    for (const uint32_t metacarpal : {6u, 11u, 16u, 21u}) {
        const uint32_t knuckle = metacarpal + 1;
        const uint32_t tip = metacarpal + 4;
        // The finger's direction in the metacarpal's frame: -Z ahead, +X to
        // the side. A turn about Y by an angle takes that much of it off.
        const glm::vec3 along = glm::transpose(glm::mat3(joints[metacarpal])) * -glm::vec3(joints[knuckle][2]);
        const float spread = std::atan2(along.x, -along.z);
        const float turnBy = spread * (1.0f - kSpreadKept);
        const glm::vec3 pivot(joints[knuckle][3]);
        const glm::mat4 turn = glm::translate(glm::mat4(1.0f), pivot) *
                               glm::rotate(glm::mat4(1.0f), turnBy, glm::normalize(glm::vec3(joints[metacarpal][1]))) *
                               glm::translate(glm::mat4(1.0f), -pivot);
        for (uint32_t m = knuckle; m <= tip; ++m) joints[m] = turn * joints[m];
    }
}

glm::mat4 nodeLocal(const nlohmann::json& node) {
    if (node.contains("matrix")) {
        std::vector<float> m = node["matrix"].get<std::vector<float>>();
        if (m.size() == 16) return glm::make_mat4(m.data());
    }
    glm::mat4 result(1.0f);
    if (node.contains("translation")) {
        const auto t = node["translation"].get<std::vector<float>>();
        if (t.size() == 3) result = glm::translate(result, glm::vec3(t[0], t[1], t[2]));
    }
    if (node.contains("rotation")) {
        const auto r = node["rotation"].get<std::vector<float>>();  // x, y, z, w
        if (r.size() == 4) result *= glm::mat4_cast(glm::quat(r[3], r[0], r[1], r[2]));
    }
    if (node.contains("scale")) {
        const auto s = node["scale"].get<std::vector<float>>();
        if (s.size() == 3) result = glm::scale(result, glm::vec3(s[0], s[1], s[2]));
    }
    return result;
}

// Skin, not the world's: tones from pale to dark, in the display encoded
// colours the world is drawn in.
glm::vec3 skinColor(float tone) {
    const glm::vec3 pale(0.93f, 0.78f, 0.68f);
    const glm::vec3 dark(0.36f, 0.24f, 0.17f);
    return glm::mix(pale, dark, tone);
}

// Without a headset the hands are held up in front of the eyes, fingers
// forward: the model hangs them down its -Y, and a quarter turn round X takes
// that to the tracking space's forward, -Z.
glm::mat4 fakePlacement(uint32_t hand) {
    const float side = hand == 0 ? -1.0f : 1.0f;
    return glm::translate(glm::mat4(1.0f), glm::vec3(side * 0.14f, -0.22f, -0.32f)) *
           glm::rotate(glm::mat4(1.0f), glm::half_pi<float>(), glm::vec3(1.0f, 0.0f, 0.0f));
}

}  // namespace

bool HandRenderer::loadMesh(uint32_t hand, const char* path) {
    Glb glb;
    if (!glb.load(path)) {
        LOG_WARNING("VR hands: ", path, " is missing or not a glTF binary");
        return false;
    }
    const auto& j = glb.json();
    if (!j.contains("meshes") || !j.contains("skins") || j["skins"].empty()) {
        LOG_WARNING("VR hands: ", path, " has no skinned mesh");
        return false;
    }
    const auto& primitive = j["meshes"][0]["primitives"][0];
    const auto& attributes = primitive["attributes"];
    std::vector<float> positions, normals, weights, inverseBind;
    std::vector<uint32_t> joints, indices;
    uint32_t pc = 0, nc = 0, jc = 0, wc = 0, ic = 0, bc = 0;
    const auto& skin = j["skins"][0];
    if (!attributes.contains("POSITION") || !attributes.contains("NORMAL") || !attributes.contains("JOINTS_0") ||
        !attributes.contains("WEIGHTS_0") || !primitive.contains("indices") ||
        !glb.read(attributes["POSITION"].get<uint32_t>(), positions, pc) || pc != 3 ||
        !glb.read(attributes["NORMAL"].get<uint32_t>(), normals, nc) || nc != 3 ||
        !glb.read(attributes["JOINTS_0"].get<uint32_t>(), joints, jc) || jc != 4 ||
        !glb.read(attributes["WEIGHTS_0"].get<uint32_t>(), weights, wc) || wc != 4 ||
        !glb.read(primitive["indices"].get<uint32_t>(), indices, ic) || ic != 1 ||
        !glb.read(skin["inverseBindMatrices"].get<uint32_t>(), inverseBind, bc) || bc != 16) {
        LOG_WARNING("VR hands: ", path, " - the mesh could not be read");
        return false;
    }

    // Each joint's name says which OpenXR joint moves it.
    const auto& skinJoints = skin["joints"];
    const auto& nodes = j["nodes"];
    if (skinJoints.size() != kModelJoints || inverseBind.size() != kModelJoints * 16) {
        LOG_WARNING("VR hands: ", path, " has ", skinJoints.size(), " joints, not ", kModelJoints);
        return false;
    }
    // Where each node sits in the model, through its parents.
    std::vector<int> parent(nodes.size(), -1);
    for (size_t n = 0; n < nodes.size(); ++n) {
        if (!nodes[n].contains("children")) continue;
        for (const auto& child : nodes[n]["children"]) {
            const size_t c = child.get<size_t>();
            if (c < parent.size()) parent[c] = static_cast<int>(n);
        }
    }
    const auto global = [&](size_t n) {
        glm::mat4 m = nodeLocal(nodes[n]);
        for (int p = parent[n]; p >= 0; p = parent[static_cast<size_t>(p)]) m = nodeLocal(nodes[p]) * m;
        return m;
    };
    Mesh& mesh = mesh_[hand];
    for (uint32_t i = 0; i < kModelJoints; ++i) {
        const size_t node = skinJoints[i].get<size_t>();
        const std::string name = node < nodes.size() ? nodes[node].value("name", "") : "";
        const auto found = openXrJointByName().find(name);
        if (found == openXrJointByName().end()) {
            LOG_WARNING("VR hands: ", path, " - joint '", name, "' is not one OpenXR reports");
            return false;
        }
        mesh.xrJoint[i] = found->second;
        mesh.inverseBind[i] = glm::make_mat4(inverseBind.data() + i * 16);
        mesh.bindPose[i] = global(node);
    }
    std::array<glm::vec3, kHandJointCount> bound{};
    for (uint32_t i = 0; i < kModelJoints; ++i) bound[mesh.xrJoint[i]] = glm::vec3(mesh.bindPose[i][3]);
    for (uint32_t j = 2; j < kHandJointCount; ++j) mesh.boneLength[j] = glm::length(bound[j] - bound[parentJoint(j)]);

    const size_t vertexCount = positions.size() / 3;
    if (normals.size() != vertexCount * 3 || joints.size() != vertexCount * 4 || weights.size() != vertexCount * 4) {
        LOG_WARNING("VR hands: ", path, " - attributes of different lengths");
        return false;
    }
    std::vector<HandVertex> vertices(vertexCount);
    for (size_t v = 0; v < vertexCount; ++v) {
        HandVertex& out = vertices[v];
        for (int c = 0; c < 3; ++c) {
            out.position[c] = positions[v * 3 + c];
            out.normal[c] = normals[v * 3 + c];
        }
        for (int c = 0; c < 4; ++c) {
            const uint32_t joint = joints[v * 4 + c];
            out.joints[c] = static_cast<uint8_t>(joint < kModelJoints ? joint : 0);
            out.weights[c] = joint < kModelJoints ? weights[v * 4 + c] : 0.0f;
        }
    }
    for (uint32_t& index : indices) {
        if (index >= vertexCount) index = 0;
    }

    // Small enough to be read from where the CPU wrote it.
    const VmaAllocator allocator = ctx_->getAllocator();
    mesh.vertices = rendering::createBuffer(allocator, vertices.size() * sizeof(HandVertex),
                                            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, VMA_MEMORY_USAGE_CPU_TO_GPU);
    mesh.indices = rendering::createBuffer(allocator, indices.size() * sizeof(uint32_t),
                                           VK_BUFFER_USAGE_INDEX_BUFFER_BIT, VMA_MEMORY_USAGE_CPU_TO_GPU);
    if (!mesh.vertices.info.pMappedData || !mesh.indices.info.pMappedData) {
        LOG_WARNING("VR hands: buffers not created");
        return false;
    }
    std::memcpy(mesh.vertices.info.pMappedData, vertices.data(), vertices.size() * sizeof(HandVertex));
    std::memcpy(mesh.indices.info.pMappedData, indices.data(), indices.size() * sizeof(uint32_t));
    mesh.indexCount = static_cast<uint32_t>(indices.size());
    return true;
}

bool HandRenderer::createCuff(VkRenderPass pass) {
    // The static, single-node GLB exported by tools/blender/cuff.py. Bake its
    // material slots into the vertex stream so the entire cuff takes one draw.
    using Vertex = CuffVertex;
    const bool glass = meridianM1() && beltMode()!=BeltMode::Off &&
                       core::envFlagEnabled("WOWEE_VR_BELT_GLASS",false);
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
    const bool meridian = meridianMode();
    const auto append = [&](bool left, const char* asset = nullptr, uint32_t triangles = 0,
                            Flask* bottle = nullptr) {
        std::vector<uint32_t> shell, stopper, seal;
        Glb glb;
        const size_t first = indices.size();
        const bool paired = pairedMeridian() && !asset;
        const std::string file = paired ? (left ? "assets/vr/PairLeft.glb" : "assets/vr/PairRight.glb") : asset ? std::string("assets/vr/")+asset+".glb" :
            left ? "assets/vr/left-rails.glb" : meridian ? "assets/vr/meridian.glb" : "assets/vr/northstar.glb";
        if (!glb.load(file.c_str())) return false;
        try {
            const auto& doc = glb.json();
            const auto& primitives = doc.at("meshes").at(0).at("primitives");
            if (primitives.size() != (paired ? (left ? 13u : 14u) : bottle || (meridian && !left && !asset) ? 8u : 7u) || doc.at("nodes").size() != 1) return false;
            if (meridian && doc.at("nodes").at(0).value("name","") != (paired ? (left ? "PairLeft" : "PairRight") : asset ? asset : left ? "LeftRails401" : "Meridian401")) return false;
            unsigned gauges = 0;
            for (const auto& primitive : primitives) {
                if (primitive.value("mode", 4) != 4) return false;
                const auto& material = doc.at("materials").at(primitive.at("material").get<size_t>());
                const auto& color = material.at("pbrMetallicRoughness").at("baseColorFactor");
                const auto& name = material.at("name");
                const unsigned meter = name == "Health" ? 1u : name == "Mana" ? 2u : 0u;
                gauges |= meter;
                glm::vec4 pigment(color.at(0).get<float>(), color.at(1).get<float>(),
                                        color.at(2).get<float>(), float(meter));
                // Lift the untextured leather and patinated metal in the cuff shader's dim light.
                if (meridian) pigment = glm::vec4(glm::pow(glm::vec3(pigment),glm::vec3(.64f)),0.f);
                const auto& attr = primitive.at("attributes");
                std::vector<float> pos, normal, uv;
                std::vector<uint32_t> tris;
                uint32_t size = 0;
                const uint32_t index = primitive.at("indices").get<uint32_t>();
                const auto type = doc.at("accessors").at(index).at("componentType").get<unsigned>();
                if ((type != 5123 && type != 5125) || !glb.read(index, tris, size) || size != 1 || tris.size()%3 ||
                    !glb.read(attr.at("POSITION").get<uint32_t>(), pos, size) || size != 3 ||
                    !glb.read(attr.at("NORMAL").get<uint32_t>(), normal, size) || size != 3 ||
                    normal.size() != pos.size()) return false;
                if (!meridian && (!glb.read(attr.at("TEXCOORD_0").get<uint32_t>(), uv, size) ||
                                  size != 2 || uv.size()/2 != pos.size()/3)) return false;
                const uint32_t base = static_cast<uint32_t>(vertices.size());
                for (uint32_t i : tris) if (i >= pos.size()/3) return false;
                if (bottle && name=="Elixir") {
                    bottle->tint = glm::vec3(color.at(0).get<float>(), color.at(1).get<float>(), color.at(2).get<float>());
                    for (size_t i=0;i<tris.size();i+=3)
                        bottle->hull.push_back({glm::make_vec3(&pos[3*tris[i]]),
                            glm::make_vec3(&pos[3*tris[i+1]]),glm::make_vec3(&pos[3*tris[i+2]])});
                    continue;
                }
                auto& target = !bottle ? indices : name=="Crystal" ? shell :
                               name=="Stopper" ? stopper : name=="Seal" ? seal : indices;
                for (uint32_t i : tris) target.push_back(base+i);
                for (size_t i = 0; i < pos.size()/3; ++i)
                    vertices.push_back({glm::make_vec3(&pos[3*i]), glm::make_vec3(&normal[3*i]), pigment, meridian ? 0.f : uv[2*i]});
            }
            if (bottle) {
                if (shell.empty() || stopper.empty() || seal.empty() || bottle->hull.empty() ||
                    indices.size()-first + shell.size()+stopper.size()+seal.size()+3*bottle->hull.size()!=3*triangles ||
                    !(fluid::volume(bottle->hull,{0,1,0},1.f)>0)) return false;
                const auto store = [&](Range& r,const auto& list) {
                    r={uint32_t(indices.size()),uint32_t(list.size())};
                    indices.insert(indices.end(),list.begin(),list.end());
                };
                store(bottle->shell,shell);
                store(bottle->plug,stopper);
                store(bottle->seal,seal);
                return true;
            }
            if (gauges != (meridian ? 0u : 3u) || indices.size()-first != (paired ? 6360u : asset ? triangles : left ? 4864u : meridian ? 3960u : 2788u)*3) return false;
            if (meridian && !asset) LOG_INFO(left ? "VR rails: geometry loaded, triangles=" : "VR Meridian: geometry loaded, triangles=", (indices.size()-first)/3);
        } catch (const nlohmann::json::exception&) {
            return false;
        }
        return true;
    };
    if (!append(false)) return false;
    cuffCount_ = static_cast<uint32_t>(indices.size());
    if (leftRailsMode()) {
        const size_t count = vertices.size();
        if (!append(true)) {
            vertices.resize(count);
            indices.resize(cuffCount_);
            LOG_WARNING("VR rails: using original rows, invalid or missing GLB");
        }
    }
    railCount_ = static_cast<uint32_t>(indices.size()) - cuffCount_;
    if (meridianM1() && beltMode() != BeltMode::Off) {
        const char* names[]{beltMode()==BeltMode::High ? "BeltHigh" : "BeltLow",
                            glass ? "GlassMana" : "BeltMana", glass ? "GlassLife" : "BeltLife"};
        const uint32_t triangles[]{7952,glass ? 858u : 932u,glass ? 1674u : 1352u};
        for (int i=0;i<3;++i) {
            beltFirst_[i] = static_cast<uint32_t>(indices.size());
            auto* bottle = glass && i ? &flasks_[i-1] : nullptr;
            if (!append(false,names[i],triangles[i],bottle)) {
                LOG_WARNING("VR belt: disabling fitting, invalid ",names[i]);
                break;
            }
            beltCount_[i] = (bottle ? bottle->shell.first : uint32_t(indices.size()))-beltFirst_[i];
        }
        labelFirst_ = static_cast<uint32_t>(indices.size());
        const auto base = static_cast<uint32_t>(vertices.size());
        for (float y : {-1.f,1.f}) for (float x : {-1.f,1.f})
            vertices.push_back({{x*.033f,y*.023f,0},{x,y,0},{0,0,0,0},0});
        for (auto idx : {0,1,2,2,1,3}) indices.push_back(base+idx);
    }
    const VkDevice device = ctx_->getDevice();
    rendering::VkShaderModule vert, frag;
    if (!vert.loadFromFile(device, "assets/shaders/vr_cuff.vert.spv") ||
        !frag.loadFromFile(device, "assets/shaders/vr_cuff.frag.spv")) return false;
    auto upload = [&](rendering::AllocatedBuffer& buffer, auto& data, VkBufferUsageFlags usage) {
        const size_t bytes = data.size() * sizeof(data.front());
        buffer = rendering::createBuffer(ctx_->getAllocator(), bytes, usage, VMA_MEMORY_USAGE_CPU_TO_GPU);
        if (!buffer.info.pMappedData) return false;
        std::memcpy(buffer.info.pMappedData, data.data(), bytes);
        return vmaFlushAllocation(ctx_->getAllocator(), buffer.allocation, 0, bytes) == VK_SUCCESS;
    };
    if (!upload(cuffVertices_, vertices, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) ||
        !upload(cuffIndices_, indices, VK_BUFFER_USAGE_INDEX_BUFFER_BIT)) return false;
    const VkVertexInputBindingDescription binding{0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
    const auto pipeline = [&](bool transparent) {
        return rendering::PipelineBuilder()
        .setShaders(vert.stageInfo(VK_SHADER_STAGE_VERTEX_BIT), frag.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
        .setVertexInput({binding}, {
            {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, position)},
            {1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(Vertex, normal)},
            {2, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(Vertex, pigment)},
            {3, 0, VK_FORMAT_R32_SFLOAT, offsetof(Vertex, u)}})
        .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
        .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
        .setDepthTest(true, !transparent, VK_COMPARE_OP_LESS_OR_EQUAL)
        .setColorBlendAttachment(transparent ? rendering::PipelineBuilder::blendAlpha() :
                                               rendering::PipelineBuilder::blendDisabled())
        .setMultisample(VK_SAMPLE_COUNT_1_BIT)
        .setLayout(layout_).setRenderPass(pass)
        .setDynamicStates(rendering::viewportAndScissorDynamic())
        .build(device, ctx_->getPipelineCache());
    };
    cuffPipeline_ = pipeline(false);
    if (bracerPass() == BracerPass::Flat) {
        if (!frag.loadFromFile(device, "assets/shaders/vr_bracer_flat.frag.spv") ||
            !(flatBracerPipeline_ = pipeline(false))) {
            LOG_ERROR("VR bracers H: flat pipeline unavailable, discard this run");
            return false;
        }
    }
    if (bracerPass() != BracerPass::Default && cuffPipeline_ && railCount_) {
        LOG_INFO("VR bracers H: pass=", bracerPass() == BracerPass::Flat ? "flat" :
                 bracerPass() == BracerPass::Pixel ? "pixel" : "normal",
                 " indices=", railCount_, " first=", cuffCount_);
    }
    if (glass && beltReady()) {
        const auto setup = [&]() {
            if (!vert.loadFromFile(device,"assets/shaders/vr_flask.vert.spv") ||
                !frag.loadFromFile(device,"assets/shaders/vr_flask.frag.spv")) return false;
            liquidPipeline_ = pipeline(false);
            glassPipeline_ = pipeline(true);
            if (!liquidPipeline_ || !glassPipeline_) return false;
            for (auto& f : flasks_) for (auto& slice : f.slices) {
                // Each clipped face generates at most two wall triangles and one lid triangle.
                slice.buffer = rendering::createBuffer(ctx_->getAllocator(),9*f.hull.size()*sizeof(Vertex),
                    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,VMA_MEMORY_USAGE_CPU_TO_GPU);
                if (!slice.buffer.info.pMappedData) return false;
            }
            return true;
        };
        if (!setup()) {
            beltCount_[2]=0;
            LOG_WARNING("VR belt: disabling fitting, glass resources unavailable");
        } else LOG_INFO("VR belt: glass active, separate liquid surfaces");
    }
    return cuffReady();
}

bool HandRenderer::create(rendering::VkContext* ctx, VkRenderPass pass) {
    destroy();
    if (!ctx || pass == VK_NULL_HANDLE) return false;
    ctx_ = ctx;
    const VkDevice device = ctx->getDevice();

    if (!loadMesh(0, "assets/vr/hands/left.glb") || !loadMesh(1, "assets/vr/hands/right.glb")) {
        LOG_WARNING("VR hands: no model - no hands");
        destroy();
        return false;
    }

    VkDescriptorSetLayoutBinding binding{};
    binding.binding = 0;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    setLayout_ = rendering::createDescriptorSetLayout(device, {binding});
    VkPushConstantRange push{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(HandPush)};
    layout_ = rendering::createPipelineLayout(device, {setLayout_}, {push});

    rendering::VkShaderModule vert;
    rendering::VkShaderModule frag;
    if (!setLayout_ || !layout_ || !vert.loadFromFile(device, "assets/shaders/vr_hand.vert.spv") ||
        !frag.loadFromFile(device, "assets/shaders/vr_hand.frag.spv")) {
        LOG_WARNING("VR hands: shaders or layouts not created - no hands");
        destroy();
        return false;
    }
    const VkVertexInputBindingDescription vertexBinding{0, sizeof(HandVertex), VK_VERTEX_INPUT_RATE_VERTEX};
    const std::vector<VkVertexInputAttributeDescription> attributes = {
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(HandVertex, position)},
        {1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(HandVertex, normal)},
        {2, 0, VK_FORMAT_R8G8B8A8_UINT, offsetof(HandVertex, joints)},
        {3, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(HandVertex, weights)},
    };
    pipeline_ = rendering::PipelineBuilder()
                    .setShaders(vert.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                                frag.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
                    .setVertexInput({vertexBinding}, attributes)
                    .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
                    // Both sides: the winding of a mirrored hand is not worth a guess.
                    .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
                    .setDepthTest(true, true, VK_COMPARE_OP_LESS_OR_EQUAL)
                    .setColorBlendAttachment(rendering::PipelineBuilder::blendDisabled())
                    .setMultisample(VK_SAMPLE_COUNT_1_BIT)
                    .setLayout(layout_)
                    .setRenderPass(pass)
                    .setDynamicStates(rendering::viewportAndScissorDynamic())
                    .build(device, ctx->getPipelineCache());
    // The alpha clear: one triangle over the whole eye, alpha alone written.
    rendering::VkShaderModule fullscreen;
    rendering::VkShaderModule mask;
    if (fullscreen.loadFromFile(device, "assets/shaders/postprocess.vert.spv") &&
        mask.loadFromFile(device, "assets/shaders/vr_hand_mask.frag.spv")) {
        VkPipelineColorBlendAttachmentState alphaOnly = rendering::PipelineBuilder::blendDisabled();
        alphaOnly.colorWriteMask = VK_COLOR_COMPONENT_A_BIT;
        maskPipeline_ = rendering::PipelineBuilder()
                            .setShaders(fullscreen.stageInfo(VK_SHADER_STAGE_VERTEX_BIT),
                                        mask.stageInfo(VK_SHADER_STAGE_FRAGMENT_BIT))
                            .setVertexInput({}, {})
                            .setTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST)
                            .setRasterization(VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE)
                            .setNoDepthTest()
                            .setColorBlendAttachment(alphaOnly)
                            .setMultisample(VK_SAMPLE_COUNT_1_BIT)
                            .setLayout(layout_)
                            .setRenderPass(pass)
                            .setDynamicStates(rendering::viewportAndScissorDynamic())
                            .build(device, ctx->getPipelineCache());
    }
    fullscreen.destroy();
    mask.destroy();
    vert.destroy();
    frag.destroy();
    if (!pipeline_ || !maskPipeline_) {
        LOG_WARNING("VR hands: pipeline not created - no hands");
        destroy();
        return false;
    }

    VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kFrames};
    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.maxSets = kFrames;
    poolInfo.poolSizeCount = 1;
    poolInfo.pPoolSizes = &size;
    VkCommandPoolCreateInfo commandPoolInfo{};
    commandPoolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    commandPoolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    commandPoolInfo.queueFamilyIndex = ctx->getGraphicsQueueFamily();
    if (vkCreateDescriptorPool(device, &poolInfo, nullptr, &pool_) != VK_SUCCESS ||
        vkCreateCommandPool(device, &commandPoolInfo, nullptr, &commandPool_) != VK_SUCCESS) {
        LOG_WARNING("VR hands: pools not created - no hands");
        destroy();
        return false;
    }
    for (uint32_t f = 0; f < kFrames; ++f) {
        ubo_[f] = rendering::createBuffer(ctx->getAllocator(), sizeof(HandUniforms),
                                          VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, VMA_MEMORY_USAGE_CPU_TO_GPU);
        VkDescriptorSetAllocateInfo alloc{};
        alloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        alloc.descriptorPool = pool_;
        alloc.descriptorSetCount = 1;
        alloc.pSetLayouts = &setLayout_;
        if (!ubo_[f].info.pMappedData || vkAllocateDescriptorSets(device, &alloc, &set_[f]) != VK_SUCCESS) {
            LOG_WARNING("VR hands: buffers or sets not created - no hands");
            destroy();
            return false;
        }
        VkDescriptorBufferInfo bufferInfo{ubo_[f].buffer, 0, sizeof(HandUniforms)};
        VkWriteDescriptorSet write{};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = set_[f];
        write.dstBinding = 0;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        write.pBufferInfo = &bufferInfo;
        vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
    }
    VkCommandBufferAllocateInfo commandInfo{};
    commandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    commandInfo.commandPool = commandPool_;
    commandInfo.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
    commandInfo.commandBufferCount = kEyeCount * kFrames;
    if (vkAllocateCommandBuffers(device, &commandInfo, &secondary_[0][0]) != VK_SUCCESS) {
        LOG_WARNING("VR hands: command buffers not created - no hands");
        destroy();
        return false;
    }
    LOG_INFO("VR hands: ", mesh_[0].indexCount / 3, " and ", mesh_[1].indexCount / 3, " triangles");
    if ((meridianMode() || core::envFlagEnabled("WOWEE_VR_CUFF", false)) && !createCuff(pass))
        LOG_WARNING("VR cuff: unavailable, check the selected GLB and shaders");
    return true;
}

void HandRenderer::destroy() {
    if (!ctx_) return;
    const VkDevice device = ctx_->getDevice();
    const VmaAllocator allocator = ctx_->getAllocator();
    if (commandPool_) vkDestroyCommandPool(device, commandPool_, nullptr);  // and its buffers
    commandPool_ = VK_NULL_HANDLE;
    std::memset(secondary_, 0, sizeof(secondary_));
    if (pool_) vkDestroyDescriptorPool(device, pool_, nullptr);
    pool_ = VK_NULL_HANDLE;
    for (uint32_t f = 0; f < kFrames; ++f) {
        if (ubo_[f].buffer) rendering::destroyBuffer(allocator, ubo_[f]);
        ubo_[f] = {};
        set_[f] = VK_NULL_HANDLE;
    }
    for (Mesh& mesh : mesh_) {
        if (mesh.vertices.buffer) rendering::destroyBuffer(allocator, mesh.vertices);
        if (mesh.indices.buffer) rendering::destroyBuffer(allocator, mesh.indices);
        mesh = {};
    }
    for (auto& f : flasks_) {
        for (auto& slice : f.slices) if (slice.buffer.buffer) rendering::destroyBuffer(allocator,slice.buffer);
        f={};
    }
    if (glassPipeline_) vkDestroyPipeline(device,glassPipeline_,nullptr);
    if (liquidPipeline_) vkDestroyPipeline(device,liquidPipeline_,nullptr);
    glassPipeline_=liquidPipeline_=VK_NULL_HANDLE;
    if (cuffPipeline_) vkDestroyPipeline(device, cuffPipeline_, nullptr);
    cuffPipeline_ = VK_NULL_HANDLE;
    if (flatBracerPipeline_) vkDestroyPipeline(device, flatBracerPipeline_, nullptr);
    flatBracerPipeline_ = VK_NULL_HANDLE;
    if (cuffVertices_.buffer) rendering::destroyBuffer(allocator, cuffVertices_);
    if (cuffIndices_.buffer) rendering::destroyBuffer(allocator, cuffIndices_);
    cuffVertices_ = {};
    cuffIndices_ = {};
    cuffCount_ = railCount_ = 0;
    for (auto& count : beltCount_) count = 0;
    if (pipeline_) vkDestroyPipeline(device, pipeline_, nullptr);
    if (maskPipeline_) vkDestroyPipeline(device, maskPipeline_, nullptr);
    maskPipeline_ = VK_NULL_HANDLE;
    if (layout_) vkDestroyPipelineLayout(device, layout_, nullptr);
    if (setLayout_) vkDestroyDescriptorSetLayout(device, setLayout_, nullptr);
    pipeline_ = VK_NULL_HANDLE;
    layout_ = VK_NULL_HANDLE;
    setLayout_ = VK_NULL_HANDLE;
    ctx_ = nullptr;
}

bool HandRenderer::prepare(uint32_t frame, const HandPoses& poses, const glm::vec3& lightDir,
                           const glm::vec3& lightColor, const glm::vec3& ambientColor, float tone) {
    if (!ready() || frame >= kFrames) return false;
    auto* uniforms = static_cast<HandUniforms*>(ubo_[frame].info.pMappedData);
    bool any = false;
    for (uint32_t hand = 0; hand < 2; ++hand) {
        const Mesh& mesh = mesh_[hand];
        draw_[frame][hand] = poses.tracked[hand] || poses.fake;
        if (!draw_[frame][hand]) continue;
        any = true;
        // Without a headset, the model's own pose held in front of the eyes.
        std::array<glm::mat4, kHandJointCount> joints{};
        if (poses.tracked[hand]) {
            joints = poses.joint[hand];
        } else {
            for (uint32_t i = 0; i < kModelJoints; ++i) {
                joints[mesh.xrJoint[i]] = fakePlacement(hand) * mesh.bindPose[i];
            }
        }
        // A hand round a controller, or the stand-in for one: the model's
        // proportions, the fingers together and curled as at rest.
        if (poses.onController[hand] || !poses.tracked[hand]) {
            fitBones(joints, mesh.boneLength);
            gatherFingers(joints);
            relaxHand(joints);
        }
        for (uint32_t i = 0; i < kModelJoints; ++i) {
            // Where the joint is now, from where it was when the mesh was bound to it.
            uniforms->skin[hand * kModelJoints + i] = joints[mesh.xrJoint[i]] * mesh.inverseBind[i];
        }
    }
    if (!any) return false;
    // The sun into the tracking space: the turn of the tracking space in the
    // world, undone. Its scale is uniform and goes in the normalising.
    const glm::vec3 trackingLight = glm::inverse(glm::mat3(poses.trackingToWorld)) * lightDir;
    uniforms->lightDir = glm::vec4(glm::length(trackingLight) > 0.0f ? glm::normalize(trackingLight)
                                                                      : glm::vec3(0.0f, -1.0f, 0.0f),
                                   0.0f);
    uniforms->lightColor = glm::vec4(lightColor, 0.0f);
    uniforms->ambientColor = glm::vec4(ambientColor, 0.0f);
    uniforms->skinColor = glm::vec4(skinColor(tone), 1.0f);
    return true;
}

void HandRenderer::prepareFlasks(uint32_t frame, const Cuff& cuff) {
    if (frame>=kFrames || !glassPipeline_ || !beltReady()) return;
    for (int i=0;i<2;++i) {
        auto& bottle = flasks_[i];
        auto& slice = bottle.slices[frame];
        const auto& m = cuff.belt[i+1];
        const glm::vec3 up = glm::normalize(glm::vec3(m[0].y,m[1].y,m[2].y));
        const float fraction = .74f*(cuff.uncorked==i ? cuff.remaining : 1.f);
        if (fraction==slice.fraction && glm::length(up-slice.up)<1e-5f) continue;
        slice.up=up;
        slice.fraction=fraction;
        slice.count=0;
        auto* out=static_cast<CuffVertex*>(slice.buffer.info.pMappedData);
        fluid::surface(bottle.hull,up,fraction,[&](auto a,auto b,auto c,auto normal,bool cap){
            for (auto p : {a,b,c})
                out[slice.count++]={p,normal,glm::vec4(bottle.tint,1),cap ? 2.f : 1.f};
        });
        if (slice.count && vmaFlushAllocation(ctx_->getAllocator(),slice.buffer.allocation,0,
                                              slice.count*sizeof(CuffVertex))!=VK_SUCCESS) {
            slice.count=0;
            slice.fraction=-1;
        }
    }
}

void HandRenderer::record(VkCommandBuffer cmd, uint32_t frame, const glm::mat4& projection,
                          const glm::mat4& fromTracking, const VkRect2D& eyeScissor, const Cuff* cuff) const {
    if (!ready() || frame >= kFrames) return;
    if (cuff) {
        if (!cuffReady()) return;
        // M1 uses tracking metres directly, other cuffs use world yards.
        // In both cases keep scene depth and bypass the controller hand mask.
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, cuffPipeline_);
        const auto draw = [&](const glm::mat4& model, uint32_t count, uint32_t start, float glow = 0.f) {
            const HandPush push{projection * (fromTracking * model), glm::vec4(cuff->levels, glow, 0)};
            vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                               0, sizeof(push), &push);
            vkCmdDrawIndexed(cmd, count, 1, start, 0, 0);
        };
        const VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &cuffVertices_.buffer, &offset);
        vkCmdBindIndexBuffer(cmd, cuffIndices_.buffer, 0, VK_INDEX_TYPE_UINT32);
        if (cuff->drawPrimary && (cuff->bracerMask & 2u)) draw(cuff->model, cuffCount_, 0);
        if (cuff->drawRails && railCount_ && (cuff->bracerMask & 1u)) {
            // Keep the same indexed draw in all H trials. Limit the scissor to
            // the top-left pixel or substitute only the fragment shader.
            const bool pixel = bracerPass() == BracerPass::Pixel;
            const VkRect2D onePixel{eyeScissor.offset, {1, 1}};
            if (pixel) vkCmdSetScissor(cmd, 0, 1, &onePixel);
            if (flatBracerPipeline_) vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, flatBracerPipeline_);
            draw(cuff->rails, railCount_, cuffCount_);
            if (flatBracerPipeline_) vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, cuffPipeline_);
            if (pixel) vkCmdSetScissor(cmd, 0, 1, &eyeScissor);
        }
        if (cuff->drawBelt && beltReady()) {
            for (int i=0;i<3;++i) draw(cuff->belt[i],beltCount_[i],beltFirst_[i],i ? cuff->beltGlow[i-1] : 0.f);
            if (cuff->showStock) for (int i=0;i<2;++i) {
                const HandPush push{projection * (fromTracking * cuff->labels[i]),
                                    glm::vec4(cuff->stock[i],float(i),cuff->liveStock ? 2.f : 1.f)};
                vkCmdPushConstants(cmd,layout_,VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                   0,sizeof(push),&push);
                vkCmdDrawIndexed(cmd,6,1,labelFirst_,0,0);
            }
            if (glassPipeline_) {
                for (int i=0;i<2;++i) {
                    const auto& bottle=flasks_[i];
                    if (cuff->uncorked!=i) {
                        draw(cuff->belt[i+1],bottle.plug.count,bottle.plug.first);
                        draw(cuff->belt[i+1],bottle.seal.count,bottle.seal.first);
                    }
                }
                const auto bindView = [&](int i){
                    const glm::mat4 localView=fromTracking*cuff->belt[i+1];
                    const HandPush push{projection*localView,
                        glm::vec4(glm::vec3(glm::inverse(localView)[3]),cuff->beltGlow[i])};
                    vkCmdPushConstants(cmd,layout_,VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                       0,sizeof(push),&push);
                };
                vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,liquidPipeline_);
                for (int i=0;i<2;++i) {
                    const auto& s=flasks_[i].slices[frame];
                    if (!s.count) continue;
                    bindView(i);
                    vkCmdBindVertexBuffers(cmd,0,1,&s.buffer.buffer,&offset);
                    vkCmdDraw(cmd,s.count,1,0,0);
                }
                vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,glassPipeline_);
                vkCmdBindVertexBuffers(cmd,0,1,&cuffVertices_.buffer,&offset);
                // The held flask normally lies in front of the belt.
                for (int slot=0;slot<2;++slot) {
                    const int i = cuff->uncorked==0 ? 1-slot : slot;
                    bindView(i);
                    const auto& shell=flasks_[i].shell;
                    vkCmdDrawIndexed(cmd,shell.count,1,shell.first,0,0);
                }
            }
        }
        return;
    }
    const glm::mat4 viewProjection = projection * fromTracking;
    const glm::vec3 eyePosition(glm::inverse(fromTracking)[3]);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, maskPipeline_);
    vkCmdDraw(cmd, 3, 1, 0, 0);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &set_[frame], 0, nullptr);
    for (uint32_t hand = 0; hand < 2; ++hand) {
        if (!draw_[frame][hand]) continue;
        const Mesh& mesh = mesh_[hand];
        const HandPush push{viewProjection, glm::vec4(eyePosition, static_cast<float>(hand * kModelJoints))};
        vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push),
                           &push);
        const VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &mesh.vertices.buffer, &offset);
        vkCmdBindIndexBuffer(cmd, mesh.indices.buffer, 0, VK_INDEX_TYPE_UINT32);
        vkCmdDrawIndexed(cmd, mesh.indexCount, 1, 0, 0, 0);
    }
}

VkCommandBuffer HandRenderer::recordSecondary(uint32_t frame, uint32_t eye, VkRenderPass pass,
                                              VkFramebuffer framebuffer, VkExtent2D extent,
                                              const glm::mat4& projection, const glm::mat4& fromTracking,
                                              const Cuff* cuff) {
    if (!ready() || frame >= kFrames || eye >= kEyeCount) return VK_NULL_HANDLE;
    VkCommandBuffer cmd = secondary_[eye][frame];
    VkCommandBufferInheritanceInfo inheritance{};
    inheritance.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
    inheritance.renderPass = pass;
    inheritance.subpass = 0;
    inheritance.framebuffer = framebuffer;
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT | VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    begin.pInheritanceInfo = &inheritance;
    if (vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS) return VK_NULL_HANDLE;
    const VkViewport viewport{0.0f, 0.0f, static_cast<float>(extent.width), static_cast<float>(extent.height),
                              0.0f, 1.0f};
    const VkRect2D scissor{{0, 0}, extent};
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &scissor);
    record(cmd, frame, projection, fromTracking, scissor, cuff);
    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) return VK_NULL_HANDLE;
    return cmd;
}

}  // namespace wowee::xr
