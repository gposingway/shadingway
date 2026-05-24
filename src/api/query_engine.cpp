// shadingway/src/api/query_engine.cpp

#include "pch.h"

#include "query_engine.h"

#include <algorithm>
#include <mutex>
#include <unordered_map>
#include <variant>

namespace shadingway::api::query {

namespace {

std::mutex                                       g_sources_mutex;
std::unordered_map<std::string, SourceProvider>  g_sources;

bool json_truthy(const nlohmann::json& v) {
    if (v.is_boolean()) return v.get<bool>();
    if (v.is_number_integer())   return v.get<int64_t>() != 0;
    if (v.is_number_unsigned())  return v.get<uint64_t>() != 0;
    if (v.is_number_float())     return v.get<double>() != 0.0;
    if (v.is_string())           return !v.get<std::string>().empty();
    if (v.is_null())             return false;
    return true;
}

// Three-way compare two JSON values. Returns negative/zero/positive.
// Strings and numbers compare lexicographically / numerically.
// Mixed-type comparisons fall back to JSON-equality + 0/1.
int compare_json(const nlohmann::json& a, const nlohmann::json& b) {
    if (a.is_number() && b.is_number()) {
        const double da = a.get<double>();
        const double db = b.get<double>();
        if (da < db) return -1;
        if (da > db) return 1;
        return 0;
    }
    if (a.is_string() && b.is_string()) {
        const auto& sa = a.get_ref<const std::string&>();
        const auto& sb = b.get_ref<const std::string&>();
        return sa.compare(sb);
    }
    if (a.is_boolean() && b.is_boolean()) {
        return (a.get<bool>() == b.get<bool>()) ? 0 : (a.get<bool>() ? 1 : -1);
    }
    // Mixed-type fallback: equality only.
    return a == b ? 0 : 1;
}

bool starts_with(const std::string& s, const std::string& prefix) {
    return s.size() >= prefix.size() &&
           s.compare(0, prefix.size(), prefix) == 0;
}

// Apply a single predicate to a record. The record is a flat JSON
// object; missing fields are treated as null.
bool eval_predicate(const nlohmann::json& pred, const nlohmann::json& record) {
    if (!pred.is_object()) return false;
    const auto field_it = pred.find("field");
    const auto op_it    = pred.find("op");
    const auto val_it   = pred.find("value");
    if (field_it == pred.end() || op_it == pred.end() || val_it == pred.end()) return false;
    if (!field_it->is_string() || !op_it->is_string()) return false;
    const std::string field = field_it->get<std::string>();
    const std::string op    = op_it->get<std::string>();
    const auto record_val_it = record.find(field);
    const nlohmann::json& rv = (record_val_it == record.end())
        ? nlohmann::json(nullptr) : *record_val_it;
    const nlohmann::json& pv = *val_it;

    if (op == "eq")    return rv == pv;
    if (op == "ne")    return rv != pv;
    if (op == "lt")    return compare_json(rv, pv) < 0;
    if (op == "lte")   return compare_json(rv, pv) <= 0;
    if (op == "gt")    return compare_json(rv, pv) > 0;
    if (op == "gte")   return compare_json(rv, pv) >= 0;
    if (op == "in") {
        if (!pv.is_array()) return false;
        for (const auto& v : pv) if (rv == v) return true;
        return false;
    }
    if (op == "prefix") {
        if (!rv.is_string() || !pv.is_string()) return false;
        return starts_with(rv.get<std::string>(), pv.get<std::string>());
    }
    if (op == "contains") {
        if (!rv.is_string() || !pv.is_string()) return false;
        return rv.get<std::string>().find(pv.get<std::string>()) != std::string::npos;
    }
    if (op == "truthy")  return json_truthy(rv);
    if (op == "falsy")   return !json_truthy(rv);
    return false;  // unknown op
}

bool eval_where(const nlohmann::json& where, const nlohmann::json& record) {
    if (where.is_null()) return true;
    if (!where.is_array()) return false;
    for (const auto& p : where) {
        if (!eval_predicate(p, record)) return false;
    }
    return true;
}

void apply_sort(std::vector<nlohmann::json>& records, const nlohmann::json& sort_spec) {
    if (!sort_spec.is_array() || sort_spec.empty()) return;

    // Pre-extract sort keys for stable behaviour with multiple keys.
    std::stable_sort(records.begin(), records.end(),
        [&](const nlohmann::json& a, const nlohmann::json& b) {
            for (const auto& key : sort_spec) {
                if (!key.is_object()) continue;
                const auto f_it = key.find("field");
                if (f_it == key.end() || !f_it->is_string()) continue;
                const std::string field = f_it->get<std::string>();
                bool desc = false;
                const auto d_it = key.find("dir");
                if (d_it != key.end() && d_it->is_string())
                    desc = d_it->get<std::string>() == "desc";

                const auto av_it = a.find(field);
                const auto bv_it = b.find(field);
                const nlohmann::json& av = (av_it == a.end()) ? nlohmann::json(nullptr) : *av_it;
                const nlohmann::json& bv = (bv_it == b.end()) ? nlohmann::json(nullptr) : *bv_it;
                const int c = compare_json(av, bv);
                if (c != 0) return desc ? (c > 0) : (c < 0);
            }
            return false;
        });
}

nlohmann::json project(const nlohmann::json& record, const std::vector<std::string>& fields) {
    if (fields.empty()) return record;
    nlohmann::json out = nlohmann::json::object();
    for (const auto& f : fields) {
        const auto it = record.find(f);
        out[f] = (it == record.end()) ? nlohmann::json(nullptr) : *it;
    }
    return out;
}

// Parse "metric:field" or just "count" / "sum:price" / "avg:foo".
struct ParsedMetric {
    std::string kind;   // count | sum | avg | min | max
    std::string field;  // empty for count
};
ParsedMetric parse_metric(const std::string& s) {
    ParsedMetric out;
    const auto colon = s.find(':');
    if (colon == std::string::npos) { out.kind = s; return out; }
    out.kind  = s.substr(0, colon);
    out.field = s.substr(colon + 1);
    return out;
}

// Build aggregate result. Supports: count, sum:field, avg:field,
// min:field, max:field. Optional group_by: emits one row per group.
nlohmann::json aggregate_records(const std::vector<nlohmann::json>& records,
                                  const nlohmann::json& agg_spec) {
    if (!agg_spec.is_object()) return nlohmann::json::object();
    const auto m_it = agg_spec.find("metric");
    const std::string metric_str = (m_it != agg_spec.end() && m_it->is_string())
        ? m_it->get<std::string>() : std::string("count");
    const auto g_it = agg_spec.find("group_by");
    const std::string group_by = (g_it != agg_spec.end() && g_it->is_string())
        ? g_it->get<std::string>() : std::string();

    const ParsedMetric m = parse_metric(metric_str);

    struct Acc {
        std::size_t count = 0;
        double      sum   = 0.0;
        double      mn    = std::numeric_limits<double>::infinity();
        double      mx    = -std::numeric_limits<double>::infinity();
    };
    std::map<std::string, Acc> groups;

    auto group_key = [&](const nlohmann::json& r) -> std::string {
        if (group_by.empty()) return "";
        const auto it = r.find(group_by);
        if (it == r.end()) return "<null>";
        if (it->is_string()) return it->get<std::string>();
        return it->dump();
    };

    for (const auto& r : records) {
        auto& acc = groups[group_key(r)];
        ++acc.count;
        if (m.kind != "count" && !m.field.empty()) {
            const auto it = r.find(m.field);
            if (it != r.end() && it->is_number()) {
                const double v = it->get<double>();
                acc.sum += v;
                if (v < acc.mn) acc.mn = v;
                if (v > acc.mx) acc.mx = v;
            }
        }
    }

    auto emit_value = [&](const Acc& acc) -> nlohmann::json {
        if (m.kind == "count") return acc.count;
        if (m.kind == "sum")   return acc.sum;
        if (m.kind == "avg")   return acc.count > 0 ? acc.sum / acc.count : 0.0;
        if (m.kind == "min") {
            if (acc.count > 0) return acc.mn;
            return nlohmann::json(nullptr);
        }
        if (m.kind == "max") {
            if (acc.count > 0) return acc.mx;
            return nlohmann::json(nullptr);
        }
        return nlohmann::json(nullptr);
    };

    if (group_by.empty()) {
        const auto& acc = groups[""];
        return {{"metric", metric_str}, {"value", emit_value(acc)}};
    }
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& [key, acc] : groups) {
        arr.push_back({{group_by, key}, {"metric", metric_str}, {"value", emit_value(acc)}});
    }
    return arr;
}

std::vector<std::string> parse_select(const nlohmann::json& sel) {
    std::vector<std::string> out;
    if (!sel.is_array()) return out;
    for (const auto& f : sel) if (f.is_string()) out.push_back(f.get<std::string>());
    return out;
}

} // namespace

void register_source(std::string name, SourceProvider provider) {
    std::lock_guard lock(g_sources_mutex);
    g_sources[std::move(name)] = std::move(provider);
}

std::vector<std::string> registered_sources() {
    std::vector<std::string> out;
    std::lock_guard lock(g_sources_mutex);
    out.reserve(g_sources.size());
    for (const auto& [k, _] : g_sources) out.push_back(k);
    std::sort(out.begin(), out.end());
    return out;
}

ExecuteResult execute(const nlohmann::json& body) {
    ExecuteResult res;
    if (!body.is_object()) {
        res.ok = false; res.http_status = 400;
        res.error = "query body must be a JSON object";
        return res;
    }
    const auto src_it = body.find("source");
    if (src_it == body.end() || !src_it->is_string()) {
        res.ok = false; res.http_status = 400;
        res.error = "missing 'source' (string)";
        return res;
    }
    const std::string source = src_it->get<std::string>();

    SourceProvider provider;
    {
        std::lock_guard lock(g_sources_mutex);
        const auto it = g_sources.find(source);
        if (it == g_sources.end()) {
            res.ok = false; res.http_status = 404;
            res.error = "unknown source: " + source;
            return res;
        }
        provider = it->second;
    }

    // Pull all records, apply filter / sort / aggregate / select / limit.
    std::vector<nlohmann::json> records = provider();

    if (auto wit = body.find("where"); wit != body.end()) {
        std::vector<nlohmann::json> filtered;
        filtered.reserve(records.size());
        for (auto& r : records) if (eval_where(*wit, r)) filtered.push_back(std::move(r));
        records = std::move(filtered);
    }

    if (auto sit = body.find("sort"); sit != body.end()) {
        apply_sort(records, *sit);
    }

    // Aggregate short-circuits the items list — aggregations summarise
    // the filtered set instead of returning the rows themselves.
    if (auto ait = body.find("aggregate"); ait != body.end()) {
        nlohmann::json agg = aggregate_records(records, *ait);
        res.body = {
            {"source",         source},
            {"total_matched",  records.size()},
            {"aggregate",      std::move(agg)},
        };
        return res;
    }

    std::size_t limit = 100;
    if (auto lit = body.find("limit"); lit != body.end() && lit->is_number_integer()) {
        limit = lit->get<std::size_t>();
        if (limit == 0)   limit = 100;
        if (limit > 5000) limit = 5000;
    }

    std::vector<std::string> select;
    if (auto sit = body.find("select"); sit != body.end()) select = parse_select(*sit);

    nlohmann::json items = nlohmann::json::array();
    for (std::size_t i = 0; i < records.size() && i < limit; ++i) {
        items.push_back(project(records[i], select));
    }

    res.body = {
        {"source",         source},
        {"count",          items.size()},
        {"total_matched",  records.size()},
        {"items",          std::move(items)},
    };
    return res;
}

} // namespace shadingway::api::query
