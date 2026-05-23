// shadingway/extraction/matrix_classifier.cpp

#include "../pch.h"
#include "matrix_classifier.h"

#include <algorithm>
#include <cmath>

namespace shadingway::extraction {

namespace {

// Numerical tolerances. These were picked to match the typical
// floating-point noise floor of single-precision matrix math (~1e-5 to
// 1e-7) plus a margin for game-side optimizations (multiplication by
// reciprocals, fused multiply-add reorderings).
constexpr float kZeroTol         = 0.001f;   // "approximately zero"
constexpr float kUnitTol         = 0.01f;    // "approximately 1.0"
constexpr float kOrthonormalTol  = 0.05f;    // row norm tolerance for orthonormality
constexpr float kStdDevScale     = 1.0f;     // stddev > this is "varying fast"
constexpr float kStabilityFloor  = 0.85f;    // stability >= this is "structural"

constexpr float kHeuristicFloor  = 0.60f;    // minimum confidence to return a role hypothesis

inline std::size_t idx(uint32_t r, uint32_t c) { return r * kMaxMatrixCols + c; }

inline bool approx_eq(float a, float b, float tol) {
    return std::fabs(a - b) <= tol;
}

inline bool approx_zero(float a, float tol = kZeroTol) {
    return std::fabs(a) <= tol;
}

} // namespace

const char* learn_source_name(ShapeLearnSource s) {
    switch (s) {
        case ShapeLearnSource::RestObservation: return "rest_observation";
        case ShapeLearnSource::Heuristic:       return "heuristic";
        case ShapeLearnSource::ManualTeach:     return "manual_teach";
        case ShapeLearnSource::Unknown:
        default:                                return "unknown";
    }
}

std::optional<ShapeLearnSource> parse_learn_source(const std::string& s) {
    if (s == "rest_observation") return ShapeLearnSource::RestObservation;
    if (s == "heuristic")        return ShapeLearnSource::Heuristic;
    if (s == "manual_teach")     return ShapeLearnSource::ManualTeach;
    if (s == "unknown")          return ShapeLearnSource::Unknown;
    return std::nullopt;
}

// ─────────────────────────────────────────────────────────────────────
// SampleAccumulator
// ─────────────────────────────────────────────────────────────────────

void SampleAccumulator::reset(uint32_t rows, uint32_t cols) {
    rows_ = std::min<uint32_t>(rows, kMaxMatrixRows);
    cols_ = std::min<uint32_t>(cols, kMaxMatrixCols);
    n_    = 0;
    sum_.fill(0.0);
    sumsq_.fill(0.0);
}

void SampleAccumulator::append(const float* cells, std::size_t count) {
    if (cells == nullptr) return;
    if (rows_ == 0 || cols_ == 0) return;

    // Source layout is rows*cols. Fold into 4x4 slots with row-major
    // promotion (input row r col c → slot [r * kMaxMatrixCols + c]).
    const std::size_t logical = static_cast<std::size_t>(rows_) * cols_;
    const std::size_t n = std::min(count, logical);
    for (std::size_t i = 0; i < n; ++i) {
        const uint32_t r = static_cast<uint32_t>(i / cols_);
        const uint32_t c = static_cast<uint32_t>(i % cols_);
        const std::size_t slot = idx(r, c);
        const double v = static_cast<double>(cells[i]);
        sum_[slot]   += v;
        sumsq_[slot] += v * v;
    }
    ++n_;
}

ShapeFingerprint SampleAccumulator::snapshot(ShapeLearnSource source) const {
    ShapeFingerprint fp{};
    fp.rows = rows_;
    fp.cols = cols_;
    fp.samples = n_;
    fp.learned_from = source;
    if (n_ == 0) return fp;

    const double inv_n = 1.0 / static_cast<double>(n_);

    for (uint32_t r = 0; r < rows_; ++r) {
        for (uint32_t c = 0; c < cols_; ++c) {
            const std::size_t slot = idx(r, c);
            const double mean = sum_[slot] * inv_n;
            const double var  = std::max(0.0, sumsq_[slot] * inv_n - mean * mean);
            const double sd   = std::sqrt(var);
            fp.mean[slot]   = static_cast<float>(mean);
            fp.stddev[slot] = static_cast<float>(sd);
            // Stability: high when stddev is near zero, low when cell
            // varies frame-to-frame. The kStdDevScale denominator
            // controls how aggressively we treat "small variation" as
            // structural — a half-unit stddev maps to 0.5 stability.
            const double stab = 1.0 - std::min(1.0, sd / kStdDevScale);
            fp.stability[slot] = static_cast<float>(stab);
        }
    }
    fp.tags = compute_tags(fp);
    return fp;
}

// ─────────────────────────────────────────────────────────────────────
// Tag computation
// ─────────────────────────────────────────────────────────────────────

StructuralTags compute_tags(const ShapeFingerprint& fp) {
    StructuralTags t{};
    if (!fp.has_data() || fp.rows < 3 || fp.cols < 3) return t;

    const bool has_row3 = (fp.rows >= 4);
    const bool has_col3 = (fp.cols >= 4);

    // bottom_row_homogeneous: m[3] ≈ (0, 0, 0, 1), structural (high stability).
    if (has_row3 && has_col3) {
        const bool row3_zeros = approx_zero(fp.mean[idx(3, 0)]) &&
                                approx_zero(fp.mean[idx(3, 1)]) &&
                                approx_zero(fp.mean[idx(3, 2)]);
        const bool row3_one   = approx_eq(fp.mean[idx(3, 3)], 1.0f, kUnitTol);
        const bool row3_stab  = fp.stability[idx(3, 0)] >= kStabilityFloor &&
                                fp.stability[idx(3, 1)] >= kStabilityFloor &&
                                fp.stability[idx(3, 2)] >= kStabilityFloor &&
                                fp.stability[idx(3, 3)] >= kStabilityFloor;
        t.bottom_row_homogeneous = row3_zeros && row3_one && row3_stab;
    }

    // perspective_divide_mark: |m[2][3]| ≈ 1 AND m[3][3] ≈ 0, both structural.
    // This is the canonical signature of a perspective projection matrix.
    if (has_col3) {
        const bool m23_unit = approx_eq(std::fabs(fp.mean[idx(2, 3)]), 1.0f, kUnitTol) &&
                              fp.stability[idx(2, 3)] >= kStabilityFloor;
        bool m33_zero = true;
        if (has_row3) {
            m33_zero = approx_zero(fp.mean[idx(3, 3)]) &&
                       fp.stability[idx(3, 3)] >= kStabilityFloor;
        }
        t.perspective_divide_mark = m23_unit && m33_zero;
    }

    // upper_3x3_orthonormal: each of rows 0..2 has Euclidean norm ≈ 1
    // over the first 3 columns. Standard property of rotation matrices.
    {
        bool all_norm_one = true;
        for (uint32_t r = 0; r < 3; ++r) {
            const float a = fp.mean[idx(r, 0)];
            const float b = fp.mean[idx(r, 1)];
            const float c = fp.mean[idx(r, 2)];
            const float n2 = a * a + b * b + c * c;
            if (!approx_eq(n2, 1.0f, kOrthonormalTol)) {
                all_norm_one = false;
                break;
            }
        }
        t.upper_3x3_orthonormal = all_norm_one;
    }

    // nonzero_translation_col: m[*][3] varies (positional information).
    if (has_col3) {
        bool any_varying = false;
        const uint32_t row_lim = has_row3 ? 3u : fp.rows;
        for (uint32_t r = 0; r < row_lim; ++r) {
            if (fp.stddev[idx(r, 3)] > kZeroTol) {
                any_varying = true;
                break;
            }
        }
        t.nonzero_translation_col = any_varying;
    }

    // diagonal_top_2x2: m[0][1] ≈ 0 AND m[1][0] ≈ 0. Projection matrices
    // have a diagonal top-2x2 (focal lengths on the diagonal).
    {
        const bool off01 = approx_zero(fp.mean[idx(0, 1)]) &&
                           fp.stability[idx(0, 1)] >= kStabilityFloor;
        const bool off10 = approx_zero(fp.mean[idx(1, 0)]) &&
                           fp.stability[idx(1, 0)] >= kStabilityFloor;
        t.diagonal_top_2x2 = off01 && off10;
    }

    return t;
}

// ─────────────────────────────────────────────────────────────────────
// Heuristic role classification
// ─────────────────────────────────────────────────────────────────────

std::optional<RoleHypothesis> classify_heuristic(const ShapeFingerprint& fp) {
    if (!fp.has_data()) return std::nullopt;
    const auto& t = fp.tags;

    struct Candidate {
        const char* name;
        float       score;
    };
    std::array<Candidate, 6> cands{};

    // mat_Proj — diagonal_top_2x2 + perspective_divide_mark, no
    // translation column (pure projection, no view bake-in).
    cands[0] = { "mat_Proj",
        (t.perspective_divide_mark ? 0.5f : 0.0f) +
        (t.diagonal_top_2x2        ? 0.3f : 0.0f) +
        (!t.nonzero_translation_col ? 0.2f : 0.0f) };

    // mat_ViewProj — perspective_divide_mark (like Proj) but the top
    // 2x2 is NOT diagonal (view rotation baked in) AND translation
    // column varies (camera position).
    cands[1] = { "mat_ViewProj",
        (t.perspective_divide_mark   ? 0.5f : 0.0f) +
        (!t.diagonal_top_2x2         ? 0.2f : 0.0f) +
        (t.nonzero_translation_col   ? 0.3f : 0.0f) };

    // mat_View — bottom_row_homogeneous + upper_3x3_orthonormal +
    // varying translation column.
    cands[2] = { "mat_View",
        (t.bottom_row_homogeneous    ? 0.4f : 0.0f) +
        (t.upper_3x3_orthonormal     ? 0.4f : 0.0f) +
        (t.nonzero_translation_col   ? 0.2f : 0.0f) };

    // mat_ViewInv — bottom_row_homogeneous + nonzero_translation_col,
    // but upper_3x3 is the TRANSPOSE of view's rotation so still
    // orthonormal.
    cands[3] = { "mat_ViewInv",
        (t.bottom_row_homogeneous    ? 0.4f : 0.0f) +
        (t.upper_3x3_orthonormal     ? 0.3f : 0.0f) +
        (t.nonzero_translation_col   ? 0.3f : 0.0f) };

    // mat_ProjInv — m[3][3] nonzero (perspective-divide reversed),
    // diagonal-ish top 2x2, no view rotation.
    {
        const bool m33_nonzero = !approx_zero(fp.mean[idx(3, 3)]);
        cands[4] = { "mat_ProjInv",
            (m33_nonzero                ? 0.5f : 0.0f) +
            (t.diagonal_top_2x2         ? 0.3f : 0.0f) +
            (!t.nonzero_translation_col ? 0.2f : 0.0f) };
    }

    // mat_ViewProjInv — m[3][3] nonzero, all cells varying fast
    // (compound transform changes every frame).
    {
        const bool m33_nonzero = !approx_zero(fp.mean[idx(3, 3)]);
        // High average stddev across the matrix.
        float total_stddev = 0.0f;
        std::size_t n = 0;
        for (uint32_t r = 0; r < fp.rows; ++r) {
            for (uint32_t c = 0; c < fp.cols; ++c) {
                total_stddev += fp.stddev[idx(r, c)];
                ++n;
            }
        }
        const float avg_stddev = n > 0 ? total_stddev / static_cast<float>(n) : 0.0f;
        const bool highly_dynamic = avg_stddev > 0.1f;
        cands[5] = { "mat_ViewProjInv",
            (m33_nonzero                ? 0.5f : 0.0f) +
            (highly_dynamic             ? 0.3f : 0.0f) +
            (t.nonzero_translation_col  ? 0.2f : 0.0f) };
    }

    // Discriminate Proj vs ViewProj (both have perspective_divide_mark)
    // and ProjInv vs ViewProjInv (both have m33 nonzero): the View*
    // variants must have nonzero_translation_col; pure Proj/ProjInv
    // must NOT. The base scoring above already handles this asymmetry
    // via inverted weights, but we apply a small explicit penalty to
    // sharpen the tiebreak.
    if (t.nonzero_translation_col) {
        cands[0].score -= 0.10f; // dampen Proj
        cands[4].score -= 0.10f; // dampen ProjInv
    } else {
        cands[1].score -= 0.10f; // dampen ViewProj
        cands[5].score -= 0.10f; // dampen ViewProjInv
    }

    // Pick the best.
    Candidate* best = nullptr;
    for (auto& c : cands) {
        if (c.score < kHeuristicFloor) continue;
        if (best == nullptr || c.score > best->score) best = &c;
    }
    if (best == nullptr) return std::nullopt;
    RoleHypothesis out;
    out.rest_name  = best->name;
    out.confidence = std::min(1.0f, best->score);
    return out;
}

// ─────────────────────────────────────────────────────────────────────
// Fingerprint similarity
// ─────────────────────────────────────────────────────────────────────

float fingerprint_similarity(const ShapeFingerprint& a, const ShapeFingerprint& b) {
    if (!a.has_data() || !b.has_data()) return 0.0f;

    const uint32_t rows = std::min(a.rows, b.rows);
    const uint32_t cols = std::min(a.cols, b.cols);
    if (rows == 0 || cols == 0) return 0.0f;

    // (1) Tag agreement — 5 boolean tags, each worth 0.1.
    float tag_score = 0.0f;
    tag_score += (a.tags.bottom_row_homogeneous   == b.tags.bottom_row_homogeneous)   ? 0.1f : 0.0f;
    tag_score += (a.tags.perspective_divide_mark  == b.tags.perspective_divide_mark)  ? 0.1f : 0.0f;
    tag_score += (a.tags.upper_3x3_orthonormal    == b.tags.upper_3x3_orthonormal)    ? 0.1f : 0.0f;
    tag_score += (a.tags.nonzero_translation_col  == b.tags.nonzero_translation_col)  ? 0.1f : 0.0f;
    tag_score += (a.tags.diagonal_top_2x2         == b.tags.diagonal_top_2x2)         ? 0.1f : 0.0f;
    // Tag block max = 0.5

    // (2) Structural-cell MSE — weighted by min-stability so cells both
    // sides agree are structural dominate. Max contribution 0.3.
    double struct_w_total = 0.0;
    double struct_err     = 0.0;
    for (uint32_t r = 0; r < rows; ++r) {
        for (uint32_t c = 0; c < cols; ++c) {
            const std::size_t s = idx(r, c);
            const float stab = std::min(a.stability[s], b.stability[s]);
            if (stab < kStabilityFloor) continue;
            const double d = static_cast<double>(a.mean[s]) - static_cast<double>(b.mean[s]);
            struct_w_total += stab;
            struct_err     += stab * d * d;
        }
    }
    float struct_score = 0.3f;
    if (struct_w_total > 0.0) {
        const double mse = struct_err / struct_w_total;
        // Penalty saturates at MSE = 1.0; closer to 0 means closer match.
        struct_score = 0.3f * static_cast<float>(std::max(0.0, 1.0 - std::min(1.0, mse)));
    }

    // (3) Variable-cell mean agreement — even though these cells vary
    // frame-to-frame, the time-averaged mean should be roughly stable
    // for similar matrices captured over similar gameplay. Max 0.2.
    double var_w_total = 0.0;
    double var_err     = 0.0;
    for (uint32_t r = 0; r < rows; ++r) {
        for (uint32_t c = 0; c < cols; ++c) {
            const std::size_t s = idx(r, c);
            const float instab = 1.0f - std::min(a.stability[s], b.stability[s]);
            if (instab < (1.0f - kStabilityFloor)) continue;
            const double d = static_cast<double>(a.mean[s]) - static_cast<double>(b.mean[s]);
            // Normalize by typical scale to avoid translation columns
            // dominating because of their large absolute values.
            const double scale = std::max(1.0,
                static_cast<double>(std::fabs(a.mean[s])) + static_cast<double>(std::fabs(b.mean[s])));
            var_w_total += instab;
            var_err     += instab * (d * d) / (scale * scale);
        }
    }
    float var_score = 0.2f;
    if (var_w_total > 0.0) {
        const double mse = var_err / var_w_total;
        var_score = 0.2f * static_cast<float>(std::max(0.0, 1.0 - std::min(1.0, mse)));
    }

    return std::clamp(tag_score + struct_score + var_score, 0.0f, 1.0f);
}

} // namespace shadingway::extraction
