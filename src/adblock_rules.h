#pragma once

#include <glib.h>

#include <cstddef>
#include <string>
#include <vector>

enum class TrackingProtectionLevel {
    Standard,
    Strict,
};

struct CompiledFilterResult {
    std::string json_array;
    size_t block_rules = 0;
    size_t allow_rules = 0;
    size_t cosmetic_rules = 0;
    size_t skipped_lines = 0;
    std::string error;
    bool valid = false;
};

struct CustomFilterList {
    std::string id;
    std::string name;
    std::string url;
    bool enabled = true;
    gint64 last_updated_us = 0;
    size_t rule_count = 0;
    size_t skipped_count = 0;
    std::string last_error;
};

// Builds a WebKit content-blocker JSON array with one ignore-previous-rules
// entry per host. Invalid or empty hosts are skipped. Returns "[]" when no
// usable hosts remain.
std::string adblock_exception_rules_json(const std::vector<std::string> &hosts);

// Compiles hosts-file lines, plain domain lists, basic ABP/uBO filter syntax,
// or a raw WebKit Content Blocker JSON array into validated WebKit JSON.
CompiledFilterResult adblock_compile_filter_text(const std::string &raw_text,
                                                 TrackingProtectionLevel level = TrackingProtectionLevel::Standard);

// Custom filter-list persistence and compilation helpers (stored per profile).
std::vector<CustomFilterList> filter_lists_load();
bool filter_list_add(const std::string &name, const std::string &url, std::string &out_id, std::string &error);
bool filter_list_set_enabled(const std::string &id, bool enabled);
bool filter_list_remove(const std::string &id);
bool filter_list_store_fetched_content(const std::string &id,
                                       const std::string &raw_text,
                                       TrackingProtectionLevel level,
                                       std::string &error);
void filter_list_record_error(const std::string &id, const std::string &error_msg);
gint64 filter_lists_last_global_update_us();
void filter_lists_note_global_update();

// Combines base filters.json, Standard/Strict built-in tracker rules, and all
// enabled custom filter lists into a single WebKit content-blocker JSON array.
std::string filter_lists_build_combined_webkit_json(const std::string &base_filters_json,
                                                    TrackingProtectionLevel level,
                                                    size_t *out_rule_count = nullptr);
