// shadingway/pipeline/dxbc_rdef.h
//
// DXBC RDEF (resource definitions) chunk parser. This is the ground-truth
// description of every constant buffer the shader reads from - CB slot
// (bind_point), CB name, variables inside the CB with name/offset/size/type.
//
// We use it to discover camera/view/projection matrices statistically:
// across all shaders classified as Normals (or any G-buffer-touching group),
// the most-common (cb_slot, offset, size, type, name) tuple is a matrix the
// renderer uses on every frame. Almost certainly the view matrix.
//
// Self-healing across FFXIV patches by construction - patches change
// bytecode CRC32 but they don't restructure renderer-level CB layouts
// unless the renderer is fundamentally rewritten. The same tuple stays
// stable across versions; only the bytecode hash changes.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace shadingway::pipeline
{

    // Shader variable type class (D3D_SHADER_VARIABLE_CLASS subset). We only
    // need to distinguish scalar / vector / matrix / opaque struct.
    enum class CbVarClass : uint8_t
    {
        Scalar = 0,
        Vector,
        Matrix,
        StructOpaque,
    };

    // Base type of a numeric variable (D3D_SHADER_VARIABLE_TYPE subset).
    enum class CbVarBase : uint8_t
    {
        Unknown = 0,
        Bool,
        Int,
        UInt,
        Float,
        Double,
    };

    const char *cb_var_class_name(CbVarClass c);
    const char *cb_var_base_name(CbVarBase b);

    struct CbVariable
    {
        std::string name; // e.g., "g_View" (or "" if RDEF stripped)
        uint32_t start_offset_bytes = 0;
        uint32_t size_bytes = 0; // full byte span (rows*columns*element*4 for floats)
        CbVarClass var_class = CbVarClass::Scalar;
        CbVarBase base_type = CbVarBase::Unknown;
        uint16_t rows = 0;
        uint16_t columns = 0;
        uint16_t element_count = 1; // 1 = scalar/single, >1 = array
    };

    struct CbDescriptor
    {
        std::string name;        // e.g., "GlobalParameters"
        uint32_t bind_point = 0; // CB slot (resolved from RDEF resource bindings)
        uint32_t size_bytes = 0; // total CB byte size
        std::vector<CbVariable> variables;
    };

    struct ParsedRdef
    {
        bool valid = false;
        uint8_t major_version = 0;
        uint8_t minor_version = 0;
        std::vector<CbDescriptor> constant_buffers;
    };

    // Parses RDEF chunk from a DXBC blob. Safe to call on malformed input.
    // Returns valid=false on bad headers; partial parse failures skip the
    // problematic CB rather than aborting the whole result.
    ParsedRdef parse_rdef(const uint8_t *dxbc, std::size_t size);

} // namespace shadingway::pipeline
