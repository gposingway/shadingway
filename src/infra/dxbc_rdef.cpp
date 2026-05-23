// shadingway/pipeline/dxbc_rdef.cpp
//
// References:
//  - Wine's d3dcompiler source (dlls/d3dcompiler_43/reflection.c)
//  - Microsoft's DXBC documentation
//  - The DirectX shader compiler open-source repository
//
// RDEF chunk layout (offsets from the start of the chunk body, AFTER the
// chunk's 4-byte magic + 4-byte size header):
//
//   [0..3]   uint32 constant_buffer_count
//   [4..7]   uint32 cb_table_offset            (chunk-relative)
//   [8..11]  uint32 resource_binding_count
//   [12..15] uint32 rb_table_offset            (chunk-relative)
//   [16]     uint8  minor_version
//   [17]     uint8  major_version
//   [18..19] uint16 program_type
//   [20..23] uint32 flags
//   [24..27] uint32 creator_offset             (chunk-relative)
//   [28..31] uint32 rd11 (SM 5.0+ only; "RD11" magic if present)
//   ... SM5+ has more fields here ...
//
// Per constant buffer (24 bytes each):
//   [0..3]   uint32 name_offset                (chunk-relative)
//   [4..7]   uint32 variable_count
//   [8..11]  uint32 variable_table_offset      (chunk-relative)
//   [12..15] uint32 cb_size_bytes
//   [16..19] uint32 cb_flags
//   [20..23] uint32 cb_type                    (D3D_CT_CBUFFER == 0)
//
// Per variable (SM 4.0: 24 bytes; SM 5.0: 40 bytes):
//   [0..3]   uint32 name_offset
//   [4..7]   uint32 start_offset_bytes
//   [8..11]  uint32 size_bytes
//   [12..15] uint32 var_flags
//   [16..19] uint32 type_offset                (chunk-relative)
//   [20..23] uint32 default_value_offset
//   SM 5.0 extras (16 more bytes):
//   [24..27] uint32 start_texture
//   [28..31] uint32 texture_size
//   [32..35] uint32 start_sampler
//   [36..39] uint32 sampler_size
//
// Per type descriptor (SM 4.0: 16 bytes; SM 5.0: 28 bytes):
//   [0..1]   uint16 var_class      (D3D_SVC_*)
//   [2..3]   uint16 base_type      (D3D_SVT_*)
//   [4..5]   uint16 rows
//   [6..7]   uint16 columns
//   [8..9]   uint16 element_count
//   [10..11] uint16 struct_member_count
//   [12..15] uint32 first_member_offset
//   SM 5.0 extras (16 more bytes for parent-type/name info)
//
// Resource bindings (28 bytes each in SM 4.0, 32 in SM 5.0; we only read
// the first 28 bytes which contain everything we need):
//   [0..3]   uint32 name_offset
//   [4..7]   uint32 binding_type    (D3D_SIT_*; CBUFFER == 0)
//   [8..11]  uint32 return_type     (n/a for CBs)
//   [12..15] uint32 dimension       (n/a for CBs)
//   [16..19] uint32 num_samples     (n/a for CBs)
//   [20..23] uint32 bind_point      (the slot we want for CBs!)
//   [24..27] uint32 bind_count

#include "../pch.h"
#include "dxbc_rdef.h"

#include <cstring>
#include <unordered_map>

namespace shadingway::pipeline {

namespace {

constexpr uint32_t fourcc(const char (&s)[5]) {
    return (uint32_t(s[0])      ) |
           (uint32_t(s[1]) <<  8) |
           (uint32_t(s[2]) << 16) |
           (uint32_t(s[3]) << 24);
}

constexpr uint32_t kDxbcMagic = fourcc("DXBC");
constexpr uint32_t kRDEF      = fourcc("RDEF");

// D3D_SHADER_VARIABLE_CLASS values we care about.
constexpr uint16_t kSvcScalar         = 0;
constexpr uint16_t kSvcVector         = 1;
constexpr uint16_t kSvcMatrixRows     = 2;
constexpr uint16_t kSvcMatrixColumns  = 3;
constexpr uint16_t kSvcStruct         = 5;

// D3D_SHADER_VARIABLE_TYPE values we care about.
constexpr uint16_t kSvtBool   = 1;
constexpr uint16_t kSvtInt    = 2;
constexpr uint16_t kSvtFloat  = 3;
constexpr uint16_t kSvtUInt   = 19;
constexpr uint16_t kSvtDouble = 39;

// D3D_SHADER_INPUT_TYPE values we care about.
constexpr uint32_t kSitCBuffer = 0;

bool read_u32(const uint8_t* base, std::size_t total_size, std::size_t off, uint32_t& out) {
    if (off + 4 > total_size) return false;
    std::memcpy(&out, base + off, 4);
    return true;
}

bool read_u16(const uint8_t* base, std::size_t total_size, std::size_t off, uint16_t& out) {
    if (off + 2 > total_size) return false;
    std::memcpy(&out, base + off, 2);
    return true;
}

std::string read_cstring(const uint8_t* base, std::size_t total_size, std::size_t off, std::size_t max_len = 256) {
    if (off >= total_size) return {};
    const auto remain = total_size - off;
    const auto* p = reinterpret_cast<const char*>(base + off);
    const std::size_t cap = (remain < max_len) ? remain : max_len;
    std::size_t len = 0;
    while (len < cap && p[len] != '\0') ++len;
    return std::string(p, len);
}

CbVarBase map_base_type(uint16_t svt) {
    switch (svt) {
        case kSvtBool:   return CbVarBase::Bool;
        case kSvtInt:    return CbVarBase::Int;
        case kSvtUInt:   return CbVarBase::UInt;
        case kSvtFloat:  return CbVarBase::Float;
        case kSvtDouble: return CbVarBase::Double;
        default:         return CbVarBase::Unknown;
    }
}

CbVarClass map_var_class(uint16_t svc) {
    switch (svc) {
        case kSvcScalar:        return CbVarClass::Scalar;
        case kSvcVector:        return CbVarClass::Vector;
        case kSvcMatrixRows:
        case kSvcMatrixColumns: return CbVarClass::Matrix;
        case kSvcStruct:        return CbVarClass::StructOpaque;
        default:                return CbVarClass::StructOpaque; // safe fallback
    }
}

} // namespace

const char* cb_var_class_name(CbVarClass c) {
    switch (c) {
        case CbVarClass::Scalar:       return "scalar";
        case CbVarClass::Vector:       return "vector";
        case CbVarClass::Matrix:       return "matrix";
        case CbVarClass::StructOpaque: return "struct";
    }
    return "?";
}

const char* cb_var_base_name(CbVarBase b) {
    switch (b) {
        case CbVarBase::Bool:    return "bool";
        case CbVarBase::Int:     return "int";
        case CbVarBase::UInt:    return "uint";
        case CbVarBase::Float:   return "float";
        case CbVarBase::Double:  return "double";
        case CbVarBase::Unknown:
        default:                 return "unknown";
    }
}

ParsedRdef parse_rdef(const uint8_t* data, std::size_t size) {
    ParsedRdef result;
    if (data == nullptr || size < 32) return result;

    uint32_t magic = 0;
    std::memcpy(&magic, data, 4);
    if (magic != kDxbcMagic) return result;

    uint32_t total_size = 0, chunk_count = 0;
    std::memcpy(&total_size,  data + 24, 4);
    std::memcpy(&chunk_count, data + 28, 4);
    if (total_size > size) return result;
    if (chunk_count == 0 || chunk_count > 64) return result;

    const std::size_t table_offset = 32;
    if (table_offset + chunk_count * 4 > size) return result;

    // Locate the RDEF chunk.
    const uint8_t* rdef_body = nullptr;
    std::size_t    rdef_size = 0;
    for (uint32_t ci = 0; ci < chunk_count; ++ci) {
        uint32_t chunk_off = 0;
        std::memcpy(&chunk_off, data + table_offset + ci * 4, 4);
        if (chunk_off + 8 > size) continue;
        uint32_t chunk_magic = 0, chunk_size = 0;
        std::memcpy(&chunk_magic, data + chunk_off + 0, 4);
        std::memcpy(&chunk_size,  data + chunk_off + 4, 4);
        if (chunk_off + 8 + chunk_size > size) continue;
        if (chunk_magic == kRDEF) {
            rdef_body = data + chunk_off + 8;
            rdef_size = chunk_size;
            break;
        }
    }
    if (rdef_body == nullptr || rdef_size < 32) return result;

    uint32_t cb_count = 0, cb_table_off = 0;
    uint32_t rb_count = 0, rb_table_off = 0;
    std::memcpy(&cb_count,     rdef_body + 0,  4);
    std::memcpy(&cb_table_off, rdef_body + 4,  4);
    std::memcpy(&rb_count,     rdef_body + 8,  4);
    std::memcpy(&rb_table_off, rdef_body + 12, 4);
    result.minor_version = rdef_body[16];
    result.major_version = rdef_body[17];

    // SM 5.0+ uses extended variable / type records.
    const bool is_sm5 = (result.major_version >= 5);
    const std::size_t var_stride  = is_sm5 ? 40 : 24;
    const std::size_t type_stride = is_sm5 ? 28 : 16;

    // Build a name → bind_point map from the resource bindings, so we can
    // resolve each CB's slot.
    std::unordered_map<std::string, uint32_t> name_to_bind_point;
    constexpr std::size_t kRbRecordStride = 28; // we read the first 28 bytes
    for (uint32_t i = 0; i < rb_count; ++i) {
        const std::size_t rec_off = rb_table_off + std::size_t(i) * kRbRecordStride;
        if (rec_off + kRbRecordStride > rdef_size) break;
        uint32_t name_off = 0, btype = 0, bp = 0;
        std::memcpy(&name_off, rdef_body + rec_off + 0,  4);
        std::memcpy(&btype,    rdef_body + rec_off + 4,  4);
        std::memcpy(&bp,       rdef_body + rec_off + 20, 4);
        if (btype != kSitCBuffer) continue;
        auto rb_name = read_cstring(rdef_body, rdef_size, name_off);
        if (rb_name.empty()) continue;
        name_to_bind_point[std::move(rb_name)] = bp;
    }

    result.valid = true;

    // Walk constant buffers.
    constexpr std::size_t kCbRecordStride = 24;
    for (uint32_t ci = 0; ci < cb_count; ++ci) {
        const std::size_t cb_off = cb_table_off + std::size_t(ci) * kCbRecordStride;
        if (cb_off + kCbRecordStride > rdef_size) break;

        uint32_t cb_name_off = 0, var_count = 0, var_table_off = 0;
        uint32_t cb_size = 0, cb_flags = 0, cb_type = 0;
        std::memcpy(&cb_name_off,    rdef_body + cb_off +  0, 4);
        std::memcpy(&var_count,      rdef_body + cb_off +  4, 4);
        std::memcpy(&var_table_off,  rdef_body + cb_off +  8, 4);
        std::memcpy(&cb_size,        rdef_body + cb_off + 12, 4);
        std::memcpy(&cb_flags,       rdef_body + cb_off + 16, 4);
        std::memcpy(&cb_type,        rdef_body + cb_off + 20, 4);
        (void)cb_flags;

        CbDescriptor cb;
        cb.name       = read_cstring(rdef_body, rdef_size, cb_name_off);
        cb.size_bytes = cb_size;
        // Resolve bind_point from resource bindings (cross-reference by name).
        if (auto it = name_to_bind_point.find(cb.name); it != name_to_bind_point.end()) {
            cb.bind_point = it->second;
        }

        // Sanity: only descriptor-type CB and reasonable variable count.
        if (cb_type != 0) continue;
        if (var_count > 1024) continue;

        for (uint32_t vi = 0; vi < var_count; ++vi) {
            const std::size_t v_off = var_table_off + std::size_t(vi) * var_stride;
            if (v_off + var_stride > rdef_size) break;

            uint32_t v_name_off = 0, v_start = 0, v_size = 0, v_type_off = 0;
            std::memcpy(&v_name_off, rdef_body + v_off +  0, 4);
            std::memcpy(&v_start,    rdef_body + v_off +  4, 4);
            std::memcpy(&v_size,     rdef_body + v_off +  8, 4);
            std::memcpy(&v_type_off, rdef_body + v_off + 16, 4);

            CbVariable v;
            v.name               = read_cstring(rdef_body, rdef_size, v_name_off);
            v.start_offset_bytes = v_start;
            v.size_bytes         = v_size;

            // Read the type descriptor.
            if (v_type_off + type_stride <= rdef_size) {
                uint16_t v_class = 0, v_btype = 0, v_rows = 0, v_cols = 0, v_elements = 0;
                std::memcpy(&v_class,    rdef_body + v_type_off + 0,  2);
                std::memcpy(&v_btype,    rdef_body + v_type_off + 2,  2);
                std::memcpy(&v_rows,     rdef_body + v_type_off + 4,  2);
                std::memcpy(&v_cols,     rdef_body + v_type_off + 6,  2);
                std::memcpy(&v_elements, rdef_body + v_type_off + 8,  2);
                v.var_class     = map_var_class(v_class);
                v.base_type     = map_base_type(v_btype);
                v.rows          = v_rows;
                v.columns       = v_cols;
                v.element_count = v_elements > 0 ? v_elements : 1;
            }
            cb.variables.push_back(std::move(v));
        }
        result.constant_buffers.push_back(std::move(cb));
    }

    return result;
}

} // namespace shadingway::pipeline
