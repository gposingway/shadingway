// shadingway/pipeline/dxbc.cpp
//
// Reference: DXBC container format documented in Microsoft's DirectX shader
// compiler source and Wine's d3dcompiler. Header layout:
//
//   [0..3]   "DXBC" magic
//   [4..19]  16-byte hash
//   [20..23] uint32  reserved (always 1)
//   [24..27] uint32  total file size in bytes
//   [28..31] uint32  chunk count N
//   [32..32+4*N]  N × uint32 chunk offsets (from start of file)
//
// Each chunk:
//   [0..3]   chunk magic (4 ASCII bytes; e.g., "OSGN", "ISGN", "RDEF", "SHEX")
//   [4..7]   uint32 chunk_size (bytes AFTER this size field)
//   [8..]    chunk_size bytes of chunk data
//
// Signature chunks (ISGN / OSGN - and the newer ISG1/OSG1/OSG5 variants we
// also accept) start with:
//   [0..3]   uint32 element_count
//   [4..7]   uint32 unknown (typically 8)
//   [8..]    element_count × 24-byte element records (OSGN) or 32-byte (OSG5/OSG1)
//
// Each OSGN element record (24 bytes):
//   [0..3]   uint32 name_offset    (from start of chunk-internal data, i.e., element_count)
//   [4..7]   uint32 semantic_index
//   [8..11]  uint32 system_value
//   [12..15] uint32 component_type
//   [16..19] uint32 register
//   [20]     uint8  mask
//   [21]     uint8  rw_mask
//   [22..23] uint16 padding (sometimes "stream"+pad)
//
// OSG5/ISG1/OSG1 add a leading uint32 "stream" field per element (28 bytes)
// and OSG1 adds another trailing uint32 - we detect by chunk-size division.

#include "../pch.h"
#include "dxbc.h"

#include <cstring>

namespace shadingway::pipeline
{

    namespace
    {

        constexpr uint32_t fourcc(const char (&s)[5])
        {
            return (uint32_t(s[0])) |
                   (uint32_t(s[1]) << 8) |
                   (uint32_t(s[2]) << 16) |
                   (uint32_t(s[3]) << 24);
        }

        constexpr uint32_t kDxbcMagic = fourcc("DXBC");
        constexpr uint32_t kISGN = fourcc("ISGN");
        constexpr uint32_t kISG1 = fourcc("ISG1");
        constexpr uint32_t kOSGN = fourcc("OSGN");
        constexpr uint32_t kOSG5 = fourcc("OSG5");
        constexpr uint32_t kOSG1 = fourcc("OSG1");

        bool read_u32(const uint8_t *base, std::size_t total_size, std::size_t off, uint32_t &out)
        {
            if (off + 4 > total_size)
                return false;
            std::memcpy(&out, base + off, 4);
            return true;
        }

        std::string read_cstring(const uint8_t *base, std::size_t total_size, std::size_t off, std::size_t max_len = 256)
        {
            if (off >= total_size)
                return {};
            const auto remain = total_size - off;
            const auto *p = reinterpret_cast<const char *>(base + off);
            const std::size_t cap = (remain < max_len) ? remain : max_len;
            // Find null terminator within cap; otherwise stop at cap.
            std::size_t len = 0;
            while (len < cap && p[len] != '\0')
                ++len;
            return std::string(p, len);
        }

        // Parse one OSGN/ISGN-family chunk. element_stride is 24/28/32 depending on variant.
        void parse_signature_chunk(const uint8_t *chunk_data, std::size_t chunk_size,
                                   std::size_t element_stride,
                                   std::vector<DxbcSignatureElement> &out)
        {
            if (chunk_size < 8)
                return;
            uint32_t element_count = 0;
            std::memcpy(&element_count, chunk_data + 0, 4);
            // Sanity: cap element count to avoid pathological loops on corrupt data.
            if (element_count > 256)
                return;

            constexpr std::size_t kHeaderSize = 8; // element_count + reserved
            const std::size_t needed = kHeaderSize + std::size_t(element_count) * element_stride;
            if (needed > chunk_size)
                return;

            out.reserve(element_count);
            for (uint32_t i = 0; i < element_count; ++i)
            {
                const std::size_t base = kHeaderSize + std::size_t(i) * element_stride;
                // The "stream" field is at base+0 for OSG5/ISG1/OSG1; for OSGN/ISGN
                // the layout starts with name_offset directly. We pick the relevant
                // sub-offsets per variant.
                uint32_t name_offset = 0, semantic_index = 0, system_value = 0,
                         component_type = 0, register_idx = 0;
                uint8_t mask = 0, rw_mask = 0;

                std::size_t cursor = base;
                if (element_stride >= 28)
                {
                    // skip "stream" uint32
                    cursor += 4;
                }
                std::memcpy(&name_offset, chunk_data + cursor + 0, 4);
                std::memcpy(&semantic_index, chunk_data + cursor + 4, 4);
                std::memcpy(&system_value, chunk_data + cursor + 8, 4);
                std::memcpy(&component_type, chunk_data + cursor + 12, 4);
                std::memcpy(&register_idx, chunk_data + cursor + 16, 4);
                mask = chunk_data[cursor + 20];
                rw_mask = chunk_data[cursor + 21];
                // (Optional padding / extra fields ignored.)

                // Resolve the semantic name string. name_offset is from the start of
                // chunk-internal data (i.e., this chunk_data pointer).
                DxbcSignatureElement e;
                e.semantic_name = read_cstring(chunk_data, chunk_size, name_offset);
                e.semantic_index = semantic_index;
                e.register_index = register_idx;
                e.component_mask = mask;
                e.component_rw_mask = rw_mask;
                e.component_type = static_cast<DxbcComponentType>(component_type);
                e.system_value = system_value;
                out.push_back(std::move(e));
            }
        }

    } // namespace

    const char *component_type_name(DxbcComponentType c)
    {
        switch (c)
        {
        case DxbcComponentType::UInt32:
            return "uint";
        case DxbcComponentType::SInt32:
            return "int";
        case DxbcComponentType::Float32:
            return "float";
        case DxbcComponentType::Unknown:
        default:
            return "unknown";
        }
    }

    ParsedDxbc parse_dxbc(const uint8_t *data, std::size_t size)
    {
        ParsedDxbc result;
        if (data == nullptr || size < 32)
            return result;

        // Header.
        uint32_t magic = 0;
        std::memcpy(&magic, data, 4);
        if (magic != kDxbcMagic)
            return result;

        uint32_t total_size = 0, chunk_count = 0;
        std::memcpy(&total_size, data + 24, 4);
        std::memcpy(&chunk_count, data + 28, 4);
        if (total_size > size)
            return result;
        if (chunk_count == 0 || chunk_count > 64)
            return result;

        const std::size_t table_offset = 32;
        if (table_offset + chunk_count * 4 > size)
            return result;

        result.valid = true;

        for (uint32_t ci = 0; ci < chunk_count; ++ci)
        {
            uint32_t chunk_off = 0;
            std::memcpy(&chunk_off, data + table_offset + ci * 4, 4);
            if (chunk_off + 8 > size)
                continue;

            uint32_t chunk_magic = 0, chunk_size = 0;
            std::memcpy(&chunk_magic, data + chunk_off + 0, 4);
            std::memcpy(&chunk_size, data + chunk_off + 4, 4);
            if (chunk_off + 8 + chunk_size > size)
                continue;
            const uint8_t *chunk_body = data + chunk_off + 8;

            // Determine signature variant + element stride.
            const bool is_input = (chunk_magic == kISGN || chunk_magic == kISG1);
            const bool is_output = (chunk_magic == kOSGN || chunk_magic == kOSG5 || chunk_magic == kOSG1);
            if (!is_input && !is_output)
                continue;

            std::size_t stride = 24;
            if (chunk_magic == kOSG5 || chunk_magic == kOSG1 || chunk_magic == kISG1)
                stride = 28;
            if (chunk_magic == kOSG1)
                stride = 32;

            // Heuristic: if claimed element count × stride doesn't fit, try other strides.
            // (Some shaders' chunk size doesn't match the stride we picked; pick the
            // smallest stride that fits.)
            if (chunk_size >= 8)
            {
                uint32_t ec = 0;
                std::memcpy(&ec, chunk_body, 4);
                const uint64_t needed = 8 + uint64_t(ec) * stride;
                if (needed > chunk_size)
                {
                    for (std::size_t alt : {24u, 28u, 32u})
                    {
                        if (8 + uint64_t(ec) * alt <= chunk_size)
                        {
                            stride = alt;
                            break;
                        }
                    }
                }
            }

            std::vector<DxbcSignatureElement> elems;
            parse_signature_chunk(chunk_body, chunk_size, stride, elems);
            if (is_input)
            {
                result.inputs = std::move(elems);
                result.has_input_signature = true;
            }
            else
            {
                result.outputs = std::move(elems);
                result.has_output_signature = true;
            }
        }

        return result;
    }

} // namespace shadingway::pipeline
