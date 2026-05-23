// shadingway/extraction/matrix_classifier.h
//
// Shape-fingerprint engine for matrix-typed constants. The v0.21
// "discover by shape, name by shape" closure at the constants layer.
//
// Concepts:
//
//   Fingerprint  — Per-cell {mean, stddev} statistics + a small set of
//                  derived structural tags (perspective-divide marker,
//                  bottom-row homogeneous, upper-3x3 orthonormal, etc.)
//                  computed across N samples of the same matrix.
//
//   Learn        — Append observed bytes to a ring buffer; recompute
//                  stats incrementally. Source of truth can be (a) REST
//                  observation of a known role-named uniform, (b)
//                  heuristic detection from the structure itself, or
//                  (c) a manual teach API call.
//
//   Commit       — Fingerprint is serialized into the rest alias JSON
//                  alongside the candidate name list so it survives
//                  process restarts AND can be hand-edited.
//
//   Detect       — Given an alias with a known shape and no name match,
//                  compute a fingerprint distance against every promoted
//                  matrix-shaped constant and return the best match.
//
// All operations here are pure — no ReShade or device dependencies. The
// caller (constant_extraction) feeds bytes in and reads classifications
// out.

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace shadingway::extraction {

// Maximum matrix dimensions supported. 4x4 covers every standard camera
// matrix. 4x3 / 3x4 are auto-promoted to 4x4 with the missing row/col
// treated as the identity (m[3][*]=[0,0,0,1]) for fingerprint purposes.
constexpr std::size_t kMaxMatrixRows = 4;
constexpr std::size_t kMaxMatrixCols = 4;
constexpr std::size_t kMaxMatrixCells = kMaxMatrixRows * kMaxMatrixCols;

// Source of a learned fingerprint. Persisted in the alias file for
// provenance.
enum class ShapeLearnSource : uint8_t {
    Unknown          = 0,
    RestObservation  = 1, // observed REST's published value, matched to a promoted constant
    Heuristic        = 2, // detected from structural tags alone
    ManualTeach      = 3, // user called /teach with an explicit canonical_name
};

const char* learn_source_name(ShapeLearnSource s);
std::optional<ShapeLearnSource> parse_learn_source(const std::string& s);

// Boolean structural tags that describe a matrix's role. Computed from
// the {mean, stability} pair, used for both heuristic detection and as
// auxiliary signals in fingerprint distance scoring.
struct StructuralTags {
    bool bottom_row_homogeneous   = false; // m[3][*] ≈ (0, 0, 0, 1)
    bool perspective_divide_mark  = false; // |m[2][3]| ≈ 1 AND m[3][3] ≈ 0
    bool upper_3x3_orthonormal    = false; // rows 0..2 have norm ≈ 1 each
    bool nonzero_translation_col  = false; // m[*][3] has nonzero variance across samples
    bool diagonal_top_2x2         = false; // m[0][1] ≈ 0 AND m[1][0] ≈ 0 (projection-like)
};

// The full fingerprint. Persisted to JSON; cheap to construct in memory.
struct ShapeFingerprint {
    uint32_t          rows = 0;     // logical (after 4x3 → 4x4 promotion)
    uint32_t          cols = 0;
    uint64_t          samples = 0;  // count of observations folded in
    ShapeLearnSource  learned_from = ShapeLearnSource::Unknown;

    // 4x4 storage regardless of logical dimensions. Cells outside the
    // logical region are zero-filled and ignored by the distance metric.
    std::array<float, kMaxMatrixCells> mean      {};
    std::array<float, kMaxMatrixCells> stddev    {};
    std::array<float, kMaxMatrixCells> stability {}; // 1.0 - clamped stddev; high = structural

    StructuralTags tags{};

    bool has_data() const { return samples > 0; }
};

// Per-promoted-constant sample buffer. Append-with-decay structure that
// supports incremental fingerprint recomputation without storing the
// full history. We keep both running sums (for mean) and running
// sums-of-squares (for stddev) — Welford's algorithm would be more
// numerically stable but the dynamic range of typical projection /
// view matrices is benign.
class SampleAccumulator {
public:
    void reset(uint32_t rows, uint32_t cols);

    // Push a fresh observation. `cells` must contain exactly
    // rows*cols floats (caller responsibility); the accumulator
    // promotes to 4x4 internally (zero-fills overflow).
    void append(const float* cells, std::size_t count);

    // Snapshot the current fingerprint. learned_from defaults to
    // Unknown — the caller stamps the correct provenance.
    ShapeFingerprint snapshot(ShapeLearnSource source) const;

    uint64_t samples() const { return n_; }
    uint32_t rows() const { return rows_; }
    uint32_t cols() const { return cols_; }

private:
    uint32_t rows_ = 0;
    uint32_t cols_ = 0;
    uint64_t n_    = 0;

    // Welford-light: running sum, running sum-of-squares, both promoted
    // to 4x4 layout. Final stddev derived as sqrt(M2 / n - (mean)^2).
    std::array<double, kMaxMatrixCells> sum_  {};
    std::array<double, kMaxMatrixCells> sumsq_{};
};

// Heuristic role detection — given a fresh fingerprint with no known
// label, infer which canonical REST surface it most likely is. Returns
// the rest_name and a confidence score in [0,1].
//
//   "mat_Proj"        — perspective_divide_mark
//   "mat_ProjInv"     — m[3][3] nonzero, structural
//   "mat_View"        — bottom_row_homogeneous AND upper_3x3_orthonormal
//   "mat_ViewInv"     — bottom_row_homogeneous AND nonzero_translation_col
//   "mat_ViewProj"    — perspective_divide_mark AND upper_3x3 NOT orthonormal
//   "mat_ViewProjInv" — m[3][3] nonzero AND varies fast (per-frame data)
//
// Returns std::nullopt if no role matches above the heuristic floor (0.6).
struct RoleHypothesis {
    std::string      rest_name;
    float            confidence = 0.0f;
};
std::optional<RoleHypothesis> classify_heuristic(const ShapeFingerprint& fp);

// Compute structural tags from a fingerprint's mean/stddev. Pure
// function; exposed for testing and overlay diagnostics.
StructuralTags compute_tags(const ShapeFingerprint& fp);

// Distance / similarity between two fingerprints. Returns a score in
// [0, 1] where 1.0 means identical. Asymmetric on dimensions: a 4x3
// against a 4x4 scores only the common region. Both inputs must have
// has_data() == true.
//
// Scoring composition:
//   - 50%: tag agreement (5 boolean tags, each worth 0.1)
//   - 30%: weighted MSE on the high-stability cells (structural shape)
//   - 20%: weighted MSE on low-stability cells (per-frame mean accuracy
//          — helps disambiguate same-structure-different-values cases
//          like view vs view-inverse)
float fingerprint_similarity(const ShapeFingerprint& a, const ShapeFingerprint& b);

} // namespace shadingway::extraction
