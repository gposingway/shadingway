// shadingway/pipeline/dxbc.h
//
// Minimal DXBC (DirectX Bytecode Container) parser. We extract just the
// pieces relevant for FFXIV shader fingerprinting:
//   - Input signature (ISGN / ISG1 / ISGN-equivalent)
//   - Output signature (OSGN / OSG5 / OSG1)
//
// For pixel shaders, the OSGN tells us which RT slots each shader writes to
// and with what component type - the strongest single signal for identifying
// Normals (writes to one RT in float4) vs. UI (writes to one RT in float4 with
// blending) vs. Material (writes alongside Normals as MRT 0+1), etc.
//
// We deliberately do NOT decode SHEX/SHDR (the actual shader instructions);
// that's out of scope. RDEF (resource bindings) is a candidate for v2 once
// we see whether ISGN/OSGN alone gives enough discrimination.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace shadingway::pipeline
{

    // Component type in a signature element. Mirrors DXBC D3D_REGISTER_COMPONENT_TYPE.
    enum class DxbcComponentType : uint8_t
    {
        Unknown = 0,
        UInt32 = 1,
        SInt32 = 2,
        Float32 = 3,
    };

    const char *component_type_name(DxbcComponentType c);

    struct DxbcSignatureElement
    {
        std::string semantic_name;     // e.g., "SV_Target", "TEXCOORD", "COLOR"
        uint32_t semantic_index = 0;   // SV_Target{N} -> N
        uint32_t register_index = 0;   // For PS output: the RT slot
        uint8_t component_mask = 0;    // 4-bit mask: which xyzw components
        uint8_t component_rw_mask = 0; // input: read; output: NOT-written (inverted)
        DxbcComponentType component_type = DxbcComponentType::Unknown;
        uint32_t system_value = 0; // D3D_NAME_* (0 for ordinary user outputs)
    };

    struct ParsedDxbc
    {
        bool valid = false;
        bool has_input_signature = false;
        bool has_output_signature = false;
        std::vector<DxbcSignatureElement> inputs;
        std::vector<DxbcSignatureElement> outputs;
    };

    // Parses a DXBC blob. Tolerant of malformed input - returns a struct with
    // valid=false on bad header; partial chunk parse failures just skip that chunk.
    // Safe to call on user-supplied memory; never throws.
    ParsedDxbc parse_dxbc(const uint8_t *data, std::size_t size);

} // namespace shadingway::pipeline
