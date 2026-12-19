#include "pipeline/wmo_loader.hpp"
#include "core/logger.hpp"
#include <cstring>
#include <glm/gtc/quaternion.hpp>

namespace wowee {
namespace pipeline {

namespace {

// WMO chunk identifiers
constexpr uint32_t MVER = 0x4D564552;  // Version
constexpr uint32_t MOHD = 0x4D4F4844;  // Header
constexpr uint32_t MOTX = 0x4D4F5458;  // Textures
constexpr uint32_t MOMT = 0x4D4F4D54;  // Materials
constexpr uint32_t MOGN = 0x4D4F474E;  // Group names
constexpr uint32_t MOGI = 0x4D4F4749;  // Group info
constexpr uint32_t MOLT = 0x4D4F4C54;  // Lights
constexpr uint32_t MODN = 0x4D4F444E;  // Doodad names
constexpr uint32_t MODD = 0x4D4F4444;  // Doodad definitions
constexpr uint32_t MODS = 0x4D4F4453;  // Doodad sets
constexpr uint32_t MOPV = 0x4D4F5056;  // Portal vertices
constexpr uint32_t MOPT = 0x4D4F5054;  // Portal info
constexpr uint32_t MOPR = 0x4D4F5052;  // Portal references

// WMO group chunk identifiers
constexpr uint32_t MOGP = 0x4D4F4750;  // Group header
constexpr uint32_t MOVI = 0x4D4F5649;  // Indices
constexpr uint32_t MOBA = 0x4D4F4241;  // Batches
constexpr uint32_t MOCV = 0x4D4F4356;  // Vertex colors
constexpr uint32_t MONR = 0x4D4F4E52;  // Normals
constexpr uint32_t MOTV = 0x4D4F5456;  // Texture coords
constexpr uint32_t MLIQ = 0x4D4C4951;  // Liquid
constexpr uint32_t MODR = 0x4D4F4452;  // Doodad references
constexpr uint32_t MOLR = 0x4D4F4C52;  // Light references

// Read utilities
template<typename T>
T read(const std::vector<uint8_t>& data, uint32_t& offset) {
    if (offset + sizeof(T) > data.size()) {
        return T{};
    }
    T value;
    std::memcpy(&value, &data[offset], sizeof(T));
    offset += sizeof(T);
    return value;
}

template<typename T>
std::vector<T> readArray(const std::vector<uint8_t>& data, uint32_t offset, uint32_t count) {
    std::vector<T> result;
    // Use 64-bit arithmetic to prevent uint32 overflow on crafted count values.
    // A large count (e.g., 0x20000001 with sizeof(T)=8) would wrap to a small
    // value in 32-bit, pass the bounds check, then cause a multi-GB allocation.
    uint64_t totalBytes = static_cast<uint64_t>(count) * sizeof(T);
    constexpr uint64_t kMaxReadBytes = 64u * 1024u * 1024u;  // 64MB sanity cap
    if (totalBytes > kMaxReadBytes || static_cast<uint64_t>(offset) + totalBytes > data.size()) {
        return result;
    }
    result.resize(count);
    std::memcpy(result.data(), &data[offset], static_cast<size_t>(totalBytes));
    return result;
}

std::string readString(const std::vector<uint8_t>& data, uint32_t offset) {
    std::string result;
    while (offset < data.size() && data[offset] != 0) {
        result += static_cast<char>(data[offset++]);
    }
    return result;
}

} // anonymous namespace

WMOModel WMOLoader::load(const std::vector<uint8_t>& wmoData) {
    WMOModel model;

    if (wmoData.size() < 8) {
        core::Logger::getInstance().error("WMO data too small");
        return model;
    }

    // WMO loader logs disabled

    uint32_t offset = 0;

    // Parse chunks
    while (offset + 8 <= wmoData.size()) {
        uint32_t chunkId = read<uint32_t>(wmoData, offset);
        uint32_t chunkSize = read<uint32_t>(wmoData, offset);

        // 64-bit, for the reason readArray gives above: offset and chunkSize
        // are both uint32 and both come from the file, so the sum wraps and a
        // crafted chunkSize walks the loop past the end of the buffer.
        if (static_cast<uint64_t>(offset) + chunkSize > wmoData.size()) {
            core::Logger::getInstance().warning("Chunk extends beyond file");
            break;
        }

        uint32_t chunkStart = offset;
        uint32_t chunkEnd = offset + chunkSize;

        switch (chunkId) {
            case MVER: {
                model.version = read<uint32_t>(wmoData, offset);
                // WMO version log disabled
                break;
            }

            case MOHD: {
                // Header - SMOHeader structure (WotLK 3.3.5a)
                model.nTextures = read<uint32_t>(wmoData, offset);   // Was missing!
                model.nGroups = read<uint32_t>(wmoData, offset);
                model.nPortals = read<uint32_t>(wmoData, offset);
                model.nLights = read<uint32_t>(wmoData, offset);
                model.nDoodadNames = read<uint32_t>(wmoData, offset);
                model.nDoodadDefs = read<uint32_t>(wmoData, offset);
                model.nDoodadSets = read<uint32_t>(wmoData, offset);

                uint32_t ambColor = read<uint32_t>(wmoData, offset);  // Ambient color (BGRA)
                // Unpack BGRA bytes to normalized [0,1] RGB
                model.ambientColor.r = ((ambColor >> 16) & 0xFF) / 255.0f;
                model.ambientColor.g = ((ambColor >>  8) & 0xFF) / 255.0f;
                model.ambientColor.b = ((ambColor >>  0) & 0xFF) / 255.0f;
                model.wmoId = read<uint32_t>(wmoData, offset);

                model.boundingBoxMin.x = read<float>(wmoData, offset);
                model.boundingBoxMin.y = read<float>(wmoData, offset);
                model.boundingBoxMin.z = read<float>(wmoData, offset);

                model.boundingBoxMax.x = read<float>(wmoData, offset);
                model.boundingBoxMax.y = read<float>(wmoData, offset);
                model.boundingBoxMax.z = read<float>(wmoData, offset);

                model.headerFlags = read<uint16_t>(wmoData, offset);
                offset += 2;  // numLod

                core::Logger::getInstance().debug("WMO header: nTextures=", model.nTextures, " nGroups=", model.nGroups);
                break;
            }

            case MOTX: {
                // Textures - raw block of null-terminated strings
                // Material texture1/texture2/texture3 are byte offsets into this chunk.
                // We must map every offset to its texture index.
                uint32_t texOffset = chunkStart;
                uint32_t texIndex = 0;
                core::Logger::getInstance().debug("MOTX chunk: ", chunkSize, " bytes");
                while (texOffset < chunkEnd) {
                    uint32_t relativeOffset = texOffset - chunkStart;

                    std::string texName = readString(wmoData, texOffset);
                    if (texName.empty()) {
                        // Skip null bytes (empty entries or padding)
                        texOffset++;
                        continue;
                    }

                    // Store mapping from byte offset to texture index
                    model.textureOffsetToIndex[relativeOffset] = texIndex;
                    model.textures.push_back(texName);
                    // MOTX texture log disabled
                    texOffset += texName.length() + 1;
                    texIndex++;
                }
                // WMO textures log disabled
                break;
            }

            case MOMT: {
                // Materials - dump raw fields to find correct layout
                uint32_t nMaterials = chunkSize / 64;  // Each material is 64 bytes
                for (uint32_t i = 0; i < nMaterials; i++) {
                    // Read all 16 uint32 fields (64 bytes)
                    uint32_t fields[16];
                    for (uint32_t& field : fields) {
                        field = read<uint32_t>(wmoData, offset);
                    }

                    // SMOMaterial layout (wowdev.wiki):
                    // 0: flags, 1: shader, 2: blendMode
                    // 3: texture_1 (MOTX offset)
                    // 4: sidnColor (emissive), 5: frameSidnColor
                    // 6: texture_2 (MOTX offset)
                    // 7: diffColor, 8: ground_type
                    // 9: texture_3 (MOTX offset)
                    // 10: color_2, 11: flags2
                    // 12-15: runtime
                    WMOMaterial mat;
                    mat.flags = fields[0];
                    mat.shader = fields[1];
                    mat.blendMode = fields[2];
                    mat.texture1 = fields[3];
                    mat.color1 = fields[4];
                    mat.texture2 = fields[6];  // Skip frameSidnColor at [5]
                    mat.color2 = fields[7];
                    mat.texture3 = fields[9];  // Skip ground_type at [8]
                    mat.color3 = fields[10];

                    model.materials.push_back(mat);
                }
                core::Logger::getInstance().debug("WMO materials: ", model.materials.size());
                break;
            }

            case MOGN: {
                // Group names - store raw chunk for offset-based lookup (MOGI nameOffset)
                if (chunkSize > 0 && chunkEnd <= wmoData.size()) {
                    model.groupNameRaw.assign(wmoData.begin() + chunkStart, wmoData.begin() + chunkEnd);
                }
                uint32_t nameOffset = chunkStart;
                while (nameOffset < chunkEnd) {
                    std::string name = readString(wmoData, nameOffset);
                    if (name.empty()) break;
                    model.groupNames.push_back(name);
                    nameOffset += name.length() + 1;
                }
                // WMO group names log disabled
                break;
            }

            case MOGI: {
                // Group info
                uint32_t nGroupInfo = chunkSize / 32;  // Each group info is 32 bytes
                for (uint32_t i = 0; i < nGroupInfo; i++) {
                    WMOGroupInfo info;
                    info.flags = read<uint32_t>(wmoData, offset);
                    info.boundingBoxMin.x = read<float>(wmoData, offset);
                    info.boundingBoxMin.y = read<float>(wmoData, offset);
                    info.boundingBoxMin.z = read<float>(wmoData, offset);
                    info.boundingBoxMax.x = read<float>(wmoData, offset);
                    info.boundingBoxMax.y = read<float>(wmoData, offset);
                    info.boundingBoxMax.z = read<float>(wmoData, offset);
                    info.nameOffset = read<int32_t>(wmoData, offset);

                    model.groupInfo.push_back(info);
                }
                core::Logger::getInstance().debug("WMO group info: ", model.groupInfo.size());
                break;
            }

            case MOLT: {
                // Lights
                // 48 bytes a light: type and useAttenuation as bytes, two of
                // padding, the colour as BGRA bytes, position, intensity, four
                // floats unused here, attenuation start and end. Read as 64
                // (type a u32, the colour four floats) every value was garbage
                // and only three quarters of the lights were read at all.
                const uint32_t nLights = chunkSize / 48;
                for (uint32_t i = 0; i < nLights && offset + 48 <= chunkEnd; i++) {
                    WMOLight light;
                    light.type = read<uint8_t>(wmoData, offset);
                    light.useAttenuation = read<uint8_t>(wmoData, offset);
                    light.pad[0] = read<uint8_t>(wmoData, offset);
                    light.pad[1] = read<uint8_t>(wmoData, offset);
                    light.pad[2] = 0;
                    const uint8_t cb = read<uint8_t>(wmoData, offset);
                    const uint8_t cg = read<uint8_t>(wmoData, offset);
                    const uint8_t cr = read<uint8_t>(wmoData, offset);
                    const uint8_t ca = read<uint8_t>(wmoData, offset);
                    light.color = glm::vec4(cr, cg, cb, ca) / 255.0f;

                    light.position.x = read<float>(wmoData, offset);
                    light.position.y = read<float>(wmoData, offset);
                    light.position.z = read<float>(wmoData, offset);

                    light.intensity = read<float>(wmoData, offset);
                    for (float& value : light.unknown) {
                        value = read<float>(wmoData, offset);
                    }
                    light.attenuationStart = read<float>(wmoData, offset);
                    light.attenuationEnd = read<float>(wmoData, offset);

                    model.lights.push_back(light);
                }
                core::Logger::getInstance().debug("WMO lights: ", model.lights.size());
                break;
            }

            case MODN: {
                // Doodad names - stored by byte offset into the MODN chunk
                // (MODD nameIndex is a byte offset, not a vector index)
                uint32_t nameOffset = 0;  // Offset relative to chunk start
                while (chunkStart + nameOffset < chunkEnd) {
                    std::string name = readString(wmoData, chunkStart + nameOffset);
                    if (!name.empty()) {
                        model.doodadNames[nameOffset] = name;
                    }
                    nameOffset += name.length() + 1;
                }
                core::Logger::getInstance().debug("Loaded ", model.doodadNames.size(), " doodad names");
                break;
            }

            case MODD: {
                // Doodad definitions
                uint32_t nDoodads = chunkSize / 40;  // Each doodad is 40 bytes
                for (uint32_t i = 0; i < nDoodads; i++) {
                    WMODoodad doodad;

                    // WMO doodad placement: name index packed in lower 24 bits, flags in upper 8.
                    // The name index is an offset into the MODN string table (doodad names).
                    constexpr uint32_t kDoodadNameIndexMask = 0x00FFFFFF;
                    uint32_t nameAndFlags = read<uint32_t>(wmoData, offset);
                    doodad.nameIndex = nameAndFlags & kDoodadNameIndexMask;

                    doodad.position.x = read<float>(wmoData, offset);
                    doodad.position.y = read<float>(wmoData, offset);
                    doodad.position.z = read<float>(wmoData, offset);

                    // C4Quaternion in file: x, y, z, w
                    doodad.rotation.x = read<float>(wmoData, offset);
                    doodad.rotation.y = read<float>(wmoData, offset);
                    doodad.rotation.z = read<float>(wmoData, offset);
                    doodad.rotation.w = read<float>(wmoData, offset);

                    doodad.scale = read<float>(wmoData, offset);

                    uint32_t color = read<uint32_t>(wmoData, offset);
                    doodad.color.b = ((color >> 0) & 0xFF) / 255.0f;
                    doodad.color.g = ((color >> 8) & 0xFF) / 255.0f;
                    doodad.color.r = ((color >> 16) & 0xFF) / 255.0f;
                    doodad.color.a = ((color >> 24) & 0xFF) / 255.0f;

                    model.doodads.push_back(doodad);
                }
                core::Logger::getInstance().debug("WMO doodads: ", model.doodads.size());
                break;
            }

            case MODS: {
                // Doodad sets: 20-byte name + 3×uint32 = 32 bytes each.
                // Use bounds check before memcpy to avoid OOB on truncated files
                // (the raw memcpy bypassed the safe read<T> template).
                uint32_t nSets = chunkSize / 32;
                for (uint32_t i = 0; i < nSets; i++) {
                    WMODoodadSet set;
                    if (offset + 20 > wmoData.size()) break;
                    std::memcpy(set.name, &wmoData[offset], 20);
                    offset += 20;
                    set.startIndex = read<uint32_t>(wmoData, offset);
                    set.count = read<uint32_t>(wmoData, offset);
                    set.padding = read<uint32_t>(wmoData, offset);

                    model.doodadSets.push_back(set);
                }
                core::Logger::getInstance().debug("WMO doodad sets: ", model.doodadSets.size());
                break;
            }

            case MOPV: {
                // Portal vertices
                uint32_t nVerts = chunkSize / 12;  // Each vertex is 3 floats
                for (uint32_t i = 0; i < nVerts; i++) {
                    glm::vec3 vert;
                    vert.x = read<float>(wmoData, offset);
                    vert.y = read<float>(wmoData, offset);
                    vert.z = read<float>(wmoData, offset);
                    model.portalVertices.push_back(vert);
                }
                break;
            }

            case MOPT: {
                // Portal info
                uint32_t nPortals = chunkSize / 20;  // Each portal reference is 20 bytes
                for (uint32_t i = 0; i < nPortals; i++) {
                    WMOPortal portal;
                    portal.startVertex = read<uint16_t>(wmoData, offset);
                    portal.vertexCount = read<uint16_t>(wmoData, offset);
                    portal.normal.x = read<float>(wmoData, offset);
                    portal.normal.y = read<float>(wmoData, offset);
                    portal.normal.z = read<float>(wmoData, offset);
                    portal.distance = read<float>(wmoData, offset);

                    model.portals.push_back(portal);
                }
                core::Logger::getInstance().debug("WMO portals: ", model.portals.size());
                break;
            }

            case MOPR: {
                // Portal references - links groups via portals
                uint32_t nRefs = chunkSize / 8;  // Each reference is 8 bytes
                for (uint32_t i = 0; i < nRefs; i++) {
                    WMOPortalRef ref;
                    ref.portalIndex = read<uint16_t>(wmoData, offset);
                    ref.groupIndex = read<uint16_t>(wmoData, offset);
                    ref.side = read<int16_t>(wmoData, offset);
                    ref.padding = read<uint16_t>(wmoData, offset);
                    model.portalRefs.push_back(ref);
                }
                core::Logger::getInstance().debug("WMO portal refs: ", model.portalRefs.size());
                break;
            }

            default:
                // Unknown chunk, skip it
                break;
        }

        offset = chunkEnd;
    }

    // Initialize groups array. Cap at a sanity limit so a hostile or
    // corrupted WMO header can't trigger a multi-gigabyte allocation -
    // Blizzard's largest real WMOs cap out around a few hundred groups.
    constexpr uint32_t kMaxWMOGroups = 4096;
    if (model.nGroups > kMaxWMOGroups) {
        core::Logger::getInstance().warning(
            "WMO: nGroups=", model.nGroups,
            " exceeds sanity cap ", kMaxWMOGroups, ", clamping");
        model.nGroups = kMaxWMOGroups;
    }
    model.groups.resize(model.nGroups);

    // WMO loaded log disabled
    return model;
}

bool WMOLoader::loadGroup(const std::vector<uint8_t>& groupData,
                          WMOModel& model,
                          uint32_t groupIndex) {
    if (groupIndex >= model.groups.size()) {
        core::Logger::getInstance().error("Invalid group index: ", groupIndex);
        return false;
    }

    if (groupData.size() < 20) {
        core::Logger::getInstance().error("WMO group file too small");
        return false;
    }

    auto& group = model.groups[groupIndex];
    group.groupId = groupIndex;
    uint16_t transBatchCount = 0;

    uint32_t offset = 0;
    bool haveTexCoords = false;
    bool haveColors = false;

    // Parse chunks in group file
    while (offset + 8 < groupData.size()) {
        uint32_t chunkId = read<uint32_t>(groupData, offset);
        uint32_t chunkSize = read<uint32_t>(groupData, offset);
        uint32_t chunkEnd = offset + chunkSize;

        // MOGP is the last chunk of a group file and holds everything to its
        // end; the client reads it that way and never trusts its size. Some
        // modded WMOs (the Stormwind harbour's lion steam tanks) store only
        // the 64-byte header size there, others (Reforged guard tower and
        // Darnassus) a hundred bytes more than the file has, and the whole
        // group was dropped.
        if (chunkId == MOGP) {
            chunkSize = static_cast<uint32_t>(groupData.size() - offset);
            chunkEnd = static_cast<uint32_t>(groupData.size());
        }

        if (chunkEnd > groupData.size()) {
            break;
        }

        if (chunkId == MVER) {
            // Version - skip
        }
        else if (chunkId == MOGP) {
            // Group header - parse sub-chunks
            // MOGP header is 68 bytes, followed by sub-chunks
            if (chunkSize < 68) {
                offset = chunkEnd;
                continue;
            }

            // Read MOGP header
            // MOGP starts with groupName(4) + descriptiveName(4) offsets into MOGN,
            // followed by flags at offset +8.
            uint32_t mogpOffset = offset;
            mogpOffset += 4; // skip groupName offset
            mogpOffset += 4; // skip descriptiveGroupName offset
            group.flags = read<uint32_t>(groupData, mogpOffset);
            bool isInterior = (group.flags & 0x2000) != 0;
            core::Logger::getInstance().debug("  Group flags: 0x", std::hex, group.flags, std::dec,
                                              (isInterior ? " (INTERIOR)" : " (exterior)"));
            group.boundingBoxMin.x = read<float>(groupData, mogpOffset);
            group.boundingBoxMin.y = read<float>(groupData, mogpOffset);
            group.boundingBoxMin.z = read<float>(groupData, mogpOffset);
            group.boundingBoxMax.x = read<float>(groupData, mogpOffset);
            group.boundingBoxMax.y = read<float>(groupData, mogpOffset);
            group.boundingBoxMax.z = read<float>(groupData, mogpOffset);
            group.portalStart = read<uint16_t>(groupData, mogpOffset);
            group.portalCount = read<uint16_t>(groupData, mogpOffset);
            transBatchCount = read<uint16_t>(groupData, mogpOffset);
            mogpOffset += 6; // intBatchCount, extBatchCount, padding
            // fogIndices: 4 × uint8 (4 bytes total, NOT 4 × uint32)
            group.fogIndices[0] = read<uint8_t>(groupData, mogpOffset);
            group.fogIndices[1] = read<uint8_t>(groupData, mogpOffset);
            group.fogIndices[2] = read<uint8_t>(groupData, mogpOffset);
            group.fogIndices[3] = read<uint8_t>(groupData, mogpOffset);
            group.liquidType = read<uint32_t>(groupData, mogpOffset);
            // Skip to end of 68-byte header
            mogpOffset = offset + 68;

            // Parse sub-chunks within MOGP
            int groupLogCount = 0;
            while (mogpOffset + 8 < chunkEnd) {
                uint32_t subChunkId = read<uint32_t>(groupData, mogpOffset);
                uint32_t subChunkSize = read<uint32_t>(groupData, mogpOffset);
                // Widened for the same reason as the root chunk loop: both
                // operands are uint32 read from the file, and a wrapped
                // subChunkEnd is smaller than mogpOffset, which every
                // "parseOffset + n <= subChunkEnd" test below then reads as
                // "no room" or, worse, as room that is not there.
                const uint64_t subChunkEnd64 =
                    static_cast<uint64_t>(mogpOffset) + subChunkSize;
                if (subChunkEnd64 > chunkEnd) {
                    break;
                }
                // Past the guard it is <= chunkEnd, so this cannot truncate.
                const uint32_t subChunkEnd = static_cast<uint32_t>(subChunkEnd64);

                // Debug: log chunk magic as string
                char magic[5] = {0};
                magic[0] = (subChunkId >> 0) & 0xFF;
                magic[1] = (subChunkId >> 8) & 0xFF;
                magic[2] = (subChunkId >> 16) & 0xFF;
                magic[3] = (subChunkId >> 24) & 0xFF;
                // Not static - previously this throttle was per-process, silencing
                // all WMO group logging after the first 30 sub-chunks globally.
                if (groupLogCount < 30) {
                    core::Logger::getInstance().debug("  WMO sub-chunk: ", magic, " (0x", std::hex, subChunkId, std::dec, ") size=", subChunkSize);
                    groupLogCount++;
                }

                if (subChunkId == 0x4D4F5654) { // MOVT - Vertices
                    uint32_t vertexCount = subChunkSize / 12; // 3 floats per vertex
                    for (uint32_t i = 0; i < vertexCount; i++) {
                        WMOVertex vertex;
                        // Keep vertices in WoW model-local coords - coordinate swap done in model matrix
                        vertex.position.x = read<float>(groupData, mogpOffset);
                        vertex.position.y = read<float>(groupData, mogpOffset);
                        vertex.position.z = read<float>(groupData, mogpOffset);
                        vertex.normal = glm::vec3(0, 0, 1);
                        vertex.texCoord = glm::vec2(0, 0);
                        vertex.color = glm::vec4(1, 1, 1, 1);
                        group.vertices.push_back(vertex);
                    }
                }
                else if (subChunkId == MOVI) { // Indices
                    uint32_t indexCount = subChunkSize / 2; // uint16_t per index
                    for (uint32_t i = 0; i < indexCount; i++) {
                        group.indices.push_back(read<uint16_t>(groupData, mogpOffset));
                    }
                }
                else if (subChunkId == 0x4D4F5059) { // MOPY - Triangle material info
                    // 2 bytes per triangle: flags (uint8) + materialId (uint8)
                    // flag 0x04 = detail/decorative geometry (no collision)
                    uint32_t triCount = subChunkSize / 2;
                    group.triFlags.resize(triCount);
                    for (uint32_t i = 0; i < triCount; i++) {
                        group.triFlags[i] = read<uint8_t>(groupData, mogpOffset);
                        read<uint8_t>(groupData, mogpOffset); // materialId (skip)
                    }
                }
                else if (subChunkId == MONR) { // Normals
                    uint32_t normalCount = subChunkSize / 12;
                    core::Logger::getInstance().debug("  MONR: ", normalCount, " normals for ", group.vertices.size(), " vertices");
                    for (uint32_t i = 0; i < normalCount && i < group.vertices.size(); i++) {
                        group.vertices[i].normal.x = read<float>(groupData, mogpOffset);
                        group.vertices[i].normal.y = read<float>(groupData, mogpOffset);
                        group.vertices[i].normal.z = read<float>(groupData, mogpOffset);
                    }
                    if (normalCount > 0 && !group.vertices.empty()) {
                        const auto& n = group.vertices[0].normal;
                        core::Logger::getInstance().debug("    First normal: (", n.x, ", ", n.y, ", ", n.z, ")");
                    }
                }
                else if (subChunkId == MOTV && !haveTexCoords) { // Texture coords
                    // The first set is the base texture's, the first MOCV the
                    // light. The second ones are for the second layer, its own
                    // coordinates and its blend: read over the first they left
                    // the Reforged guard tower smooth and unlit.
                    haveTexCoords = true;
                    // Update texture coords for existing vertices
                    uint32_t texCoordCount = subChunkSize / 8;
                    core::Logger::getInstance().debug("  MOTV: ", texCoordCount, " tex coords for ", group.vertices.size(), " vertices");
                    for (uint32_t i = 0; i < texCoordCount && i < group.vertices.size(); i++) {
                        group.vertices[i].texCoord.x = read<float>(groupData, mogpOffset);
                        group.vertices[i].texCoord.y = read<float>(groupData, mogpOffset);
                    }
                    if (texCoordCount > 0 && !group.vertices.empty()) {
                        core::Logger::getInstance().debug("    First UV: (", group.vertices[0].texCoord.x, ", ", group.vertices[0].texCoord.y, ")");
                    }
                }
                else if (subChunkId == MOCV && !haveColors) { // Vertex colors
                    haveColors = true;
                    // Update vertex colors
                    uint32_t colorCount = subChunkSize / 4;
                    core::Logger::getInstance().debug("  MOCV: ", colorCount, " vertex colors for ", group.vertices.size(), " vertices");
                    for (uint32_t i = 0; i < colorCount && i < group.vertices.size(); i++) {
                        uint8_t b = read<uint8_t>(groupData, mogpOffset);
                        uint8_t g = read<uint8_t>(groupData, mogpOffset);
                        uint8_t r = read<uint8_t>(groupData, mogpOffset);
                        uint8_t a = read<uint8_t>(groupData, mogpOffset);
                        group.vertices[i].color = glm::vec4(r/255.0f, g/255.0f, b/255.0f, a/255.0f);
                    }
                    if (colorCount > 0 && !group.vertices.empty()) {
                        const auto& c = group.vertices[0].color;
                        core::Logger::getInstance().debug("    First color: (", c.r, ", ", c.g, ", ", c.b, ", ", c.a, ")");
                    }
                }
                else if (subChunkId == MOBA) { // Batches
                    // SMOBatch structure (24 bytes):
                    // - 6 x int16 bounding box (12 bytes)
                    // - uint32 startIndex (4 bytes)
                    // - uint16 count (2 bytes)
                    // - uint16 minIndex (2 bytes)
                    // - uint16 maxIndex (2 bytes)
                    // - uint8 flags (1 byte)
                    // - uint8 material_id (1 byte)
                    uint32_t batchCount = subChunkSize / 24;
                    for (uint32_t i = 0; i < batchCount; i++) {
                        WMOBatch batch;
                        mogpOffset += 12; // Skip bounding box (6 x int16 = 12 bytes)
                        batch.startIndex = read<uint32_t>(groupData, mogpOffset);
                        batch.indexCount = read<uint16_t>(groupData, mogpOffset);
                        batch.startVertex = read<uint16_t>(groupData, mogpOffset);
                        batch.lastVertex = read<uint16_t>(groupData, mogpOffset);
                        batch.flags = read<uint8_t>(groupData, mogpOffset);
                        batch.materialId = read<uint8_t>(groupData, mogpOffset);
                        group.batches.push_back(batch);

                        // Non-static so each group gets its own throttle window.
                        if (static_cast<int>(i) < 15) {
                            core::Logger::getInstance().debug("  Batch[", i, "]: start=", batch.startIndex,
                                " count=", batch.indexCount, " verts=[", batch.startVertex, "-",
                                batch.lastVertex, "] mat=", static_cast<int>(batch.materialId), " flags=", static_cast<int>(batch.flags));
                        }
                    }
                }
                else if (subChunkId == MOLR) { // The lights of this group
                    const uint32_t count = subChunkSize / 2;
                    group.lightRefs.reserve(count);
                    for (uint32_t i = 0; i < count; i++) group.lightRefs.push_back(read<uint16_t>(groupData, mogpOffset));
                }
                else if (subChunkId == MODR) { // The doodads standing in this group
                    const uint32_t count = subChunkSize / 2;
                    group.doodadRefs.reserve(count);
                    for (uint32_t i = 0; i < count; i++) group.doodadRefs.push_back(read<uint16_t>(groupData, mogpOffset));
                }
                else if (subChunkId == MLIQ) { // MLIQ - WMO liquid data
                    // Basic WotLK layout:
                    // uint32 xVerts, yVerts, xTiles, yTiles
                    // float  baseX, baseY, baseZ
                    // uint16 materialId
                    // (optional pad/unknown bytes)
                    // followed by vertex/tile payload
                    uint32_t parseOffset = mogpOffset;
                    if (parseOffset + 30 <= subChunkEnd) {
                        group.liquid.xVerts = read<uint32_t>(groupData, parseOffset);
                        group.liquid.yVerts = read<uint32_t>(groupData, parseOffset);
                        group.liquid.xTiles = read<uint32_t>(groupData, parseOffset);
                        group.liquid.yTiles = read<uint32_t>(groupData, parseOffset);
                        group.liquid.basePosition.x = read<float>(groupData, parseOffset);
                        group.liquid.basePosition.y = read<float>(groupData, parseOffset);
                        group.liquid.basePosition.z = read<float>(groupData, parseOffset);
                        group.liquid.materialId = read<uint16_t>(groupData, parseOffset);

                        // Keep parser resilient across minor format variants:
                        // prefer explicit per-vertex floats, otherwise fall back to flat.
                        const size_t vertexCount =
                            static_cast<size_t>(group.liquid.xVerts) * static_cast<size_t>(group.liquid.yVerts);
                        const size_t tileCount =
                            static_cast<size_t>(group.liquid.xTiles) * static_cast<size_t>(group.liquid.yTiles);
                        const size_t bytesRemaining = (subChunkEnd > parseOffset) ? (subChunkEnd - parseOffset) : 0;

                        group.liquid.heights.clear();
                        group.liquid.flags.clear();

                        // MLIQ vertex data: each vertex is 8 bytes -
                        // 4 bytes flow/unknown data + 4 bytes float height.
                        const size_t VERTEX_STRIDE = 8; // bytes per vertex
                        if (vertexCount > 0 && bytesRemaining >= vertexCount * VERTEX_STRIDE) {
                            group.liquid.heights.resize(vertexCount);
                            for (size_t i = 0; i < vertexCount; i++) {
                                parseOffset += 4; // skip flow/unknown data
                                group.liquid.heights[i] = read<float>(groupData, parseOffset);
                            }
                        } else if (vertexCount > 0 && bytesRemaining >= vertexCount * sizeof(float)) {
                            // Fallback: try reading as plain floats if stride doesn't fit
                            group.liquid.heights.resize(vertexCount);
                            for (size_t i = 0; i < vertexCount; i++) {
                                group.liquid.heights[i] = read<float>(groupData, parseOffset);
                            }
                        } else if (vertexCount > 0) {
                            group.liquid.heights.resize(vertexCount, group.liquid.basePosition.z);
                        }

                        if (tileCount > 0 && parseOffset + tileCount <= subChunkEnd) {
                            group.liquid.flags.resize(tileCount);
                            std::memcpy(group.liquid.flags.data(), &groupData[parseOffset], tileCount);
                        } else if (tileCount > 0) {
                            group.liquid.flags.resize(tileCount, 0);
                        }

                        if (group.liquid.materialId == 0) {
                            group.liquid.materialId = static_cast<uint16_t>(group.liquidType);
                        }
                    }
                }

                mogpOffset = subChunkEnd;
            }
        }

        offset = chunkEnd;
    }

    // The vertex colours of a room, as the client prepares them at load. Unless
    // the root says they are final (0x8), the file holds them with the
    // building's ambient baked in and the alpha as a strength. Taken as stored,
    // then doubled with the ambient added on top, about half the vertices of
    // Northshire Abbey and the Goldshire inn went past white. Halved here
    // because the room shader doubles them. Rooms only: the sky-lit and
    // exterior groups have their own, already tuned, use of these colours.
    constexpr uint32_t kHasVertexColors = 0x4, kExteriorLit = 0x40, kInterior = 0x2000;
    if (!(model.headerFlags & 0x8) && (group.flags & kHasVertexColors) &&
        (group.flags & kInterior) && !(group.flags & kExteriorLit)) {
        const glm::vec3 ambient = (model.headerFlags & 0x2) ? glm::vec3(0.0f) : model.ambientColor;
        // Vertices of the transition batches come first in the buffer.
        size_t firstInterior = 0;
        if (transBatchCount > 0 && transBatchCount <= group.batches.size()) {
            firstInterior = static_cast<size_t>(group.batches[transBatchCount - 1].lastVertex) + 1;
        }
        for (size_t i = 0; i < group.vertices.size(); ++i) {
            glm::vec4& c = group.vertices[i].color;
            const glm::vec3 stored(c);
            const glm::vec3 light = i < firstInterior
                ? (stored - ambient) * (1.0f - c.a)
                : stored * (1.0f + c.a * 255.0f / 64.0f) - ambient;
            c = glm::vec4(glm::clamp(light, 0.0f, 1.0f) * 0.5f, c.a);
        }
    }

    // Create a default batch if none were loaded
    if (group.batches.empty() && !group.indices.empty()) {
        WMOBatch batch;
        batch.startIndex = 0;
        batch.indexCount = static_cast<uint16_t>(group.indices.size());
        batch.materialId = 0;
        group.batches.push_back(batch);
    }

    core::Logger::getInstance().debug("WMO group ", groupIndex, " loaded: ",
                                      group.vertices.size(), " vertices, ",
                                      group.indices.size(), " indices, ",
                                      group.batches.size(), " batches");
    return !group.vertices.empty() && !group.indices.empty();
}

namespace {

/// A group lit from within: indoors, and the sky does not light it as well.
bool isRoomGroup(const WMOGroup& group) {
    constexpr uint32_t kExterior = 0x8, kExteriorLit = 0x40, kInterior = 0x2000;
    return !(group.flags & kExterior) && (group.flags & kInterior) && !(group.flags & kExteriorLit);
}

} // namespace

std::vector<bool> doodadsInRooms(const WMOModel& model) {
    std::vector<bool> out(model.doodads.size(), false);
    for (const auto& group : model.groups) {
        if (!isRoomGroup(group)) continue;
        for (uint16_t ref : group.doodadRefs) {
            if (ref < out.size()) out[ref] = true;
        }
    }
    return out;
}

std::vector<std::vector<uint16_t>> doodadIndoorGroups(const WMOModel& model) {
    // Open to the sky counts as outdoors: a district's courtyards are not
    // exterior groups, and their trees rise over the roofs in front of them.
    constexpr uint32_t kExterior = 0x8, kExteriorLit = 0x40;
    std::vector<std::vector<uint16_t>> out(model.doodads.size());
    std::vector<bool> outdoors(model.doodads.size(), false);
    for (size_t gi = 0; gi < model.groups.size() && gi <= 0xFFFF; ++gi) {
        const auto& group = model.groups[gi];
        for (uint16_t ref : group.doodadRefs) {
            if (ref >= out.size()) continue;
            if (group.flags & (kExterior | kExteriorLit)) outdoors[ref] = true;
            else out[ref].push_back(static_cast<uint16_t>(gi));
        }
    }
    for (size_t i = 0; i < out.size(); ++i) {
        if (outdoors[i]) out[i].clear();
    }
    return out;
}

std::vector<DoodadRoomLight> doodadRoomLights(const WMOModel& model) {
    std::vector<DoodadRoomLight> out(model.doodads.size());
    // The interior's fixed light when no light of the building is near:
    // from above and a little aside, as the client's default interior sun.
    const glm::vec3 kFromAbove = glm::normalize(glm::vec3(0.30822f, 0.30822f, 0.9f));
    constexpr float kNearLight = 30.0f;
    constexpr uint32_t kHasVertexColors = 0x4;
    size_t roomDoodads = 0, litByWalls = 0;
    for (const auto& group : model.groups) {
        if (!isRoomGroup(group)) continue;
        for (uint16_t ref : group.doodadRefs) {
            if (ref >= model.doodads.size()) continue;
            const auto& doodad = model.doodads[ref];
            DoodadRoomLight& light = out[ref];
            light.inRoom = true;
            light.ambient = model.ambientColor;
            light.direct = glm::vec3(doodad.color);
            light.toLight = kFromAbove;
            ++roomDoodads;
            // The light baked into the room round it (raiseToWallLight): the
            // wardrobe and the paintings of a Reforged house drew near black
            // against its lit walls. The vertex colours, which the loader
            // halves and the room shader doubles.
            if (group.flags & kHasVertexColors) {
                glm::vec3 sum(0.0f);
                size_t count = 0;
                for (float radius : {4.0f, 8.0f}) {
                    sum = glm::vec3(0.0f);
                    count = 0;
                    for (const auto& v : group.vertices) {
                        const glm::vec3 d = v.position - doodad.position;
                        if (glm::dot(d, d) > radius * radius) continue;
                        sum += glm::vec3(v.color) * 2.0f;
                        ++count;
                    }
                    if (count >= 8) break;
                }
                if (count > 0) {
                    const glm::vec3 wall = glm::clamp(sum / static_cast<float>(count), 0.0f, 1.0f);
                    const glm::vec3 before = light.direct;
                    raiseToWallLight(light.ambient, light.direct, wall);
                    if (glm::any(glm::greaterThan(light.direct, before + 0.05f))) ++litByWalls;
                }
            }
            // The nearest light of its own room: the building's nearest may
            // hang in the next room, behind the wall the doodad is on - a
            // shop's painting was lit from behind and drew in the ambient alone.
            float best = kNearLight * kNearLight;
            for (uint16_t li : group.lightRefs) {
                if (li >= model.lights.size()) continue;
                const glm::vec3 d = model.lights[li].position - doodad.position;
                const float d2 = glm::dot(d, d);
                if (d2 < best && d2 > 1e-4f) {
                    best = d2;
                    light.toLight = d / std::sqrt(d2);
                }
            }
        }
    }
    if (litByWalls > 0) {
        LOG_INFO("WMO room doodads lit by their walls: ", litByWalls, " of ", roomDoodads);
    }
    return out;
}

} // namespace pipeline
} // namespace wowee
