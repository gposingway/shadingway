// shadingway/pipeline/shader_persister.cpp

#include "pch.h"
#include "shader_persister.h"

#include "../core/app_info.h"
#include "../core/logging.h"
#include "../ffxiv/known_hashes.h"

#include <chrono>
#include <ctime>
#include <fstream>
#include <nlohmann/json.hpp>
#include <optional>

namespace shadingway::pipeline
{

    namespace
    {

        constexpr const char *kRootSubdir = "shadingway-shaders";

        std::string iso_utc_now()
        {
            const auto now = std::chrono::system_clock::now();
            const auto t_c = std::chrono::system_clock::to_time_t(now);
            std::tm tm_buf;
            ::gmtime_s(&tm_buf, &t_c);
            char buf[32];
            std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm_buf);
            return buf;
        }

        nlohmann::json signature_element_to_json(const DxbcSignatureElement &e)
        {
            return {
                {"semantic_name", e.semantic_name},
                {"semantic_index", e.semantic_index},
                {"register", e.register_index},
                {"mask", e.component_mask},
                {"rw_mask", e.component_rw_mask},
                {"component_type", component_type_name(e.component_type)},
                {"system_value", e.system_value},
            };
        }

        nlohmann::json manifest_for(const ShaderProfileSnapshot &s,
                                    const std::string &bytecode_relative_path)
        {
            nlohmann::json doc;
            doc["pipeline_handle"] = s.pipeline_handle;
            doc["sha256"] = s.hashed ? to_hex(s.sha256) : "";
            doc["crc32"] = s.crc32;
            doc["is_compute"] = s.is_compute;
            doc["bytecode_size"] = s.bytecode_size;
            doc["bytecode_captured"] = s.bytecode_captured;
            doc["bytecode_path"] = bytecode_relative_path;
            doc["resolved_group"] = ffxiv::group_name(s.resolved_group);
            doc["first_seen_seq"] = s.first_seen_seq;
            doc["first_seen_timestamp_us"] = s.first_seen_timestamp_us;
            doc["bind_count"] = s.bind_count;
            doc["hashed"] = s.hashed;
            doc["dxbc_parsed"] = s.dxbc_parsed;
            doc["signature_evaluated"] = s.signature_evaluated;
            doc["captured_at_iso"] = iso_utc_now();

            // Parsed DXBC signatures (the cherry on top - offline analysis can skip
            // re-parsing if these are already in the manifest).
            nlohmann::json inputs = nlohmann::json::array();
            for (const auto &e : s.parsed_dxbc.inputs)
                inputs.push_back(signature_element_to_json(e));
            nlohmann::json outputs = nlohmann::json::array();
            for (const auto &e : s.parsed_dxbc.outputs)
                outputs.push_back(signature_element_to_json(e));
            doc["parsed_dxbc"] = {
                {"valid", s.parsed_dxbc.valid},
                {"has_input_signature", s.parsed_dxbc.has_input_signature},
                {"has_output_signature", s.parsed_dxbc.has_output_signature},
                {"inputs", inputs},
                {"outputs", outputs},
            };

            // Session/game context for cross-run correlation.
            const auto target = core::get_target_info();
            doc["game_target"] = {
                {"exe_filename", target.exe_filename},
                {"file_version", target.file_version},
                {"product_version", target.product_version},
            };

            return doc;
        }

        void push_error(PersistStats &stats, std::string msg)
        {
            constexpr std::size_t kMaxErrors = 16;
            if (stats.errors.size() < kMaxErrors)
            {
                stats.errors.push_back(std::move(msg));
            }
        }

    } // namespace

    std::filesystem::path ShaderPersister::root_directory()
    {
        if (!resolved_)
        {
            resolved_root_ = std::filesystem::absolute(kRootSubdir);
            resolved_ = true;
        }
        return resolved_root_;
    }

    bool ShaderPersister::ensure_directory(const std::filesystem::path &dir, PersistStats &stats)
    {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (ec)
        {
            push_error(stats, "create_directories(" + dir.string() + "): " + ec.message());
            return false;
        }
        return true;
    }

    bool ShaderPersister::write_file_atomic(const std::filesystem::path &path,
                                            const void *data, std::size_t size,
                                            PersistStats &stats)
    {
        try
        {
            const auto tmp = std::filesystem::path(path).concat(".tmp");
            {
                std::ofstream out(tmp, std::ios::binary);
                if (!out)
                {
                    push_error(stats, "open(" + tmp.string() + ") failed");
                    return false;
                }
                out.write(reinterpret_cast<const char *>(data), static_cast<std::streamsize>(size));
                if (!out)
                {
                    push_error(stats, "write(" + tmp.string() + ") failed");
                    return false;
                }
            }
            std::error_code ec;
            std::filesystem::rename(tmp, path, ec);
            if (ec)
            {
                push_error(stats, "rename(" + tmp.string() + " -> " + path.string() + "): " + ec.message());
                return false;
            }
            return true;
        }
        catch (const std::exception &e)
        {
            push_error(stats, std::string("write_file_atomic exception: ") + e.what());
            return false;
        }
    }

    PersistStats ShaderPersister::dump_all()
    {
        PersistStats stats;
        const auto root = root_directory();
        stats.root_directory = root.string();

        if (!ensure_directory(root, stats))
            return stats;
        if (!ensure_directory(root / "manifest", stats))
            return stats;
        if (!ensure_directory(root / "bytecode", stats))
            return stats;

        // Snapshot the SHA list briefly, then process without holding the lock.
        // We use the public list() method which returns value-copy snapshots.
        auto &table = shader_profiles();

        // list() pages through results; pull all in chunks to avoid huge single
        // allocations. We size the limit generously since each snapshot is small.
        constexpr std::size_t kPageSize = 2048;
        std::vector<ShaderProfileSnapshot> all;
        std::size_t offset = 0;
        while (true)
        {
            auto page = table.list(std::nullopt, kPageSize, offset);
            if (page.empty())
                break;
            all.insert(all.end(),
                       std::make_move_iterator(page.begin()),
                       std::make_move_iterator(page.end()));
            if (page.size() < kPageSize)
                break;
            offset += kPageSize;
        }

        // Pre-create shard directories so each per-shader write doesn't probe FS.
        for (unsigned i = 0; i < 256; ++i)
        {
            char shard[3];
            std::snprintf(shard, sizeof(shard), "%02x", i);
            ensure_directory(root / "manifest" / shard, stats);
            ensure_directory(root / "bytecode" / shard, stats);
        }

        for (const auto &snapshot : all)
        {
            // Lazy mode: skip profiles not yet hashed - they're not content-
            // addressable until the Hashing stage promotes them.
            if (!snapshot.hashed)
            {
                ++stats.shaders_skipped_unhashed;
                continue;
            }
            const auto sha_hex = to_hex(snapshot.sha256);
            const std::string shard = sha_hex.substr(0, 2);

            const auto bytecode_path = root / "bytecode" / shard / (sha_hex + ".dxbc");
            const auto manifest_path = root / "manifest" / shard / (sha_hex + ".json");

            // Skip if both files already exist (cross-session dedup).
            const bool bytecode_exists = std::filesystem::exists(bytecode_path);
            const bool manifest_exists = std::filesystem::exists(manifest_path);
            if (bytecode_exists && manifest_exists)
            {
                ++stats.shaders_skipped_exists;
                continue;
            }

            // Write bytecode first (if available). Profile may exist without
            // bytecode if the in-memory cap was reached at capture time.
            if (!bytecode_exists)
            {
                auto bytes = table.bytecode_for_sha(snapshot.sha256);
                if (bytes.empty())
                {
                    ++stats.shaders_skipped_no_bytecode;
                }
                else
                {
                    if (write_file_atomic(bytecode_path, bytes.data(), bytes.size(), stats))
                    {
                        stats.bytes_written += bytes.size();
                    }
                }
            }

            // Write manifest (always - even if bytecode missing, the metadata is
            // useful and the next session may capture the bytecode).
            if (!manifest_exists)
            {
                const auto relative = std::string("../bytecode/") + shard + "/" + sha_hex + ".dxbc";
                const auto doc = manifest_for(snapshot, relative);
                const auto serialized = doc.dump(2);
                if (write_file_atomic(manifest_path, serialized.data(), serialized.size(), stats))
                {
                    stats.bytes_written += serialized.size();
                }
            }

            ++stats.shaders_written;
        }

        ::shadingway::logging::info(std::string("shader_persister: dump_all wrote ") +
                                    std::to_string(stats.shaders_written) +
                                    " shaders (" +
                                    std::to_string(stats.bytes_written / 1024) +
                                    " KB) to " + stats.root_directory);

        return stats;
    }

    ShaderPersister &shader_persister()
    {
        static ShaderPersister p;
        return p;
    }

} // namespace shadingway::pipeline
