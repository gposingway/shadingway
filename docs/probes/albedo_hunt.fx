// shadingway/docs/probes/albedo_hunt.fx
//
// Live RT probe visualizer for the albedo hunt (Phase 6).
//
// HOW TO USE
//
//   1. Copy this file into your ReShade shaders folder, e.g.:
//      <FFXIV>/reshade-shaders/Shaders/albedo_hunt.fx
//
//   2. In-game, open ReShade overlay (Home/Insert), enable "Albedo Hunt".
//      Until shadingway has configured a probe, this displays full red
//      (the "no data bound to ALBEDO_PROBE" sentinel).
//
//   3. Configure a probe via the shadingway API. For example, to test
//      "RT slot 2 of the dual-RT Normals/Material draws":
//
//        curl -X POST http://127.0.0.1:48756/api/v1/extraction/probe \
//          -H 'Content-Type: application/json' \
//          -d '{ "semantic_name": "ALBEDO_PROBE",
//                "source_group":  "Normals",
//                "path":          "pixel",
//                "slot":          2 }'
//
//      Shadingway will start `copy_resource`-ing current_rtvs[2] into the
//      probe texture every frame a Normals-classified PS draws.
//
//   4. Adjust the Mode uniform below to view different channels:
//        0 = RGB straight
//        1 = R only
//        2 = G only
//        3 = B only
//        4 = A only
//        5 = unpacked normal-octahedral (treat RG as packed normals)
//
//   5. Try other RT slots until one looks like albedo:
//      - slot 0 → Normals (usually green-ish, no shading)
//      - slot 1 → Material (grey-ish, roughness/metalness in channels)
//      - slot 2..4 → candidates for albedo, emissive, etc.
//
//   6. To switch off, DELETE the probe:
//        curl -X DELETE http://127.0.0.1:48756/api/v1/extraction/probe
//
// Phase 6 deliverable: when one of the probes lights up as a recognizable
// scene-colored buffer, that's the ALBEDO RT. Promote it to a permanent
// semantic in extraction_manager and signature.json.

#include "ReShade.fxh"

uniform int Mode <
    ui_label    = "View mode";
    ui_type     = "combo";
    ui_items    = "RGB\0R only\0G only\0B only\0A only\0RG as oct-normal\0";
> = 0;

uniform float Opacity <
    ui_label   = "Overlay opacity";
    ui_type    = "drag";
    ui_min     = 0.0;
    ui_max     = 1.0;
    ui_step    = 0.01;
> = 1.0;

uniform bool ShowDiagnostic <
    ui_label = "Show 'no probe bound' indicator";
    ui_tooltip = "If checked, a solid red fill is shown when the probe is\n"
                 "configured but has not delivered data, or when the probe\n"
                 "is not configured at all.";
> = true;

// The texture-binding is populated by shadingway via
// `runtime->update_texture_bindings("ALBEDO_PROBE", srv, srv_srgb)` once a
// probe is configured AND has captured at least one frame. Until then this
// reads as zero - covered by the ShowDiagnostic red-fill below.
//
// CAVEAT: the red-fill diagnostic fires whenever every channel of the
// sampled texel is exactly zero. A bound-but-currently-black RT (e.g., the
// camera is pointed at the skybox void) will also trigger the diagnostic.
// If you see red WHILE the probe API reports binding_active=true and
// copy_count>0, the probe is working - you're just sampling black pixels.
// Try Mode 4 (A only) to disambiguate: an unbound texture has zero alpha
// everywhere; a real RT usually has some non-zero alpha somewhere.
texture ProbeTex : ALBEDO_PROBE;
sampler ProbeSampler {
    Texture = ProbeTex;
    AddressU = CLAMP; AddressV = CLAMP;
    MinFilter = LINEAR; MagFilter = LINEAR;
};

float3 OctToNormal(float2 e) {
    // Standard octahedral decode (Meyer et al). Inputs in 0..1, outputs in -1..1.
    float2 f = e * 2.0 - 1.0;
    float3 n = float3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
    float  t = saturate(-n.z);
    n.xy += (n.xy >= 0.0 ? -t : t);
    return normalize(n);
}

float4 PS_AlbedoHunt(float4 vpos : SV_Position, float2 uv : TEXCOORD) : SV_Target {
    float4 src = tex2D(ProbeSampler, uv);

    // If the texture is zero everywhere (probe unbound / no data yet), the
    // diagnostic fill makes that visible instead of an invisible no-op.
    if (ShowDiagnostic && all(src.rgba == 0.0)) {
        return float4(1.0, 0.0, 0.0, Opacity);
    }

    float3 col;
    if      (Mode == 0) col = src.rgb;
    else if (Mode == 1) col = src.rrr;
    else if (Mode == 2) col = src.ggg;
    else if (Mode == 3) col = src.bbb;
    else if (Mode == 4) col = src.aaa;
    else if (Mode == 5) col = OctToNormal(src.rg) * 0.5 + 0.5;
    else                col = src.rgb;

    return float4(col, Opacity);
}

technique AlbedoHunt <
    ui_label   = "Albedo Hunt (Shadingway probe)";
    ui_tooltip = "Visualizes the shadingway ALBEDO_PROBE texture binding. "
                 "Configure the probe target via the shadingway HTTP API; "
                 "see comments at the top of albedo_hunt.fx.";
> {
    pass {
        VertexShader = PostProcessVS;
        PixelShader  = PS_AlbedoHunt;
    }
}
