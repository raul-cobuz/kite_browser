#include "extension_dnr.h"
#include "extension_zip.h"

#include <glib.h>
#include <jsc/jsc.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

int failures = 0;

void check(bool condition, const char *label) {
    if (!condition) {
        std::fprintf(stderr, "FAIL %s\n", label);
        failures++;
    }
}

struct ZipEntryInput {
    std::string name;
    std::string data;
    uint32_t external_attrs = 0100644u << 16; // regular file
    bool is_dir = false;
};

uint32_t crc32_compute(const std::string &data) {
    uint32_t crc = 0xffffffffu;
    for (unsigned char b : data) {
        crc ^= b;
        for (int i = 0; i < 8; i++)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

void append_u16(std::string &buf, uint16_t v) {
    buf.push_back(static_cast<char>(v & 0xff));
    buf.push_back(static_cast<char>((v >> 8) & 0xff));
}

void append_u32(std::string &buf, uint32_t v) {
    buf.push_back(static_cast<char>(v & 0xff));
    buf.push_back(static_cast<char>((v >> 8) & 0xff));
    buf.push_back(static_cast<char>((v >> 16) & 0xff));
    buf.push_back(static_cast<char>((v >> 24) & 0xff));
}

void write_test_zip(const fs::path &path, const std::vector<ZipEntryInput> &entries) {
    std::string out;
    std::string central;
    uint32_t count = 0;

    for (const auto &e : entries) {
        uint32_t offset = static_cast<uint32_t>(out.size());
        uint32_t crc = e.is_dir ? 0u : crc32_compute(e.data);
        uint32_t size = e.is_dir ? 0u : static_cast<uint32_t>(e.data.size());
        uint16_t name_len = static_cast<uint16_t>(e.name.size());

        // Local file header
        append_u32(out, 0x04034b50u);
        append_u16(out, 20);
        append_u16(out, 0);
        append_u16(out, 0); // store
        append_u16(out, 0);
        append_u16(out, 0);
        append_u32(out, crc);
        append_u32(out, size);
        append_u32(out, size);
        append_u16(out, name_len);
        append_u16(out, 0);
        out += e.name;
        if (!e.is_dir)
            out += e.data;

        // Central directory header
        append_u32(central, 0x02014b50u);
        append_u16(central, (3u << 8) | 20u); // UNIX created-by
        append_u16(central, 20);
        append_u16(central, 0);
        append_u16(central, 0);
        append_u16(central, 0);
        append_u16(central, 0);
        append_u32(central, crc);
        append_u32(central, size);
        append_u32(central, size);
        append_u16(central, name_len);
        append_u16(central, 0);
        append_u16(central, 0);
        append_u16(central, 0);
        append_u16(central, 0);
        append_u32(central, e.external_attrs);
        append_u32(central, offset);
        central += e.name;
        count++;
    }

    uint32_t cd_offset = static_cast<uint32_t>(out.size());
    uint32_t cd_size = static_cast<uint32_t>(central.size());
    out += central;

    // End of central directory
    append_u32(out, 0x06054b50u);
    append_u16(out, 0);
    append_u16(out, 0);
    append_u16(out, static_cast<uint16_t>(count));
    append_u16(out, static_cast<uint16_t>(count));
    append_u32(out, cd_size);
    append_u32(out, cd_offset);
    append_u16(out, 0);

    std::ofstream f(path, std::ios::binary);
    f.write(out.data(), static_cast<std::streamsize>(out.size()));
    check(f.good(), "wrote test zip file");
}

std::string json_prop_str(JSCValue *obj, const char *prop) {
    g_autoptr(JSCValue) v = jsc_value_object_get_property(obj, prop);
    if (!v || !jsc_value_is_string(v))
        return "";
    g_autofree gchar *s = jsc_value_to_string(v);
    return s ? s : "";
}

void test_url_filter_translation() {
    check(dnr_url_filter_to_webkit_regex("") == ".*", "empty urlFilter -> .*");
    check(dnr_url_filter_to_webkit_regex("*") == ".*", "wildcard urlFilter -> .*");
    check(dnr_url_filter_to_webkit_regex("||example.com") == "^[^:]+://([^/]+\\.)?example\\.com",
          "||domain anchor");
    check(dnr_url_filter_to_webkit_regex("||ads.example.com^") ==
              "^[^:]+://([^/]+\\.)?ads\\.example\\.com[^a-zA-Z0-9_.%-]",
          "||domain^ separator");
    check(dnr_url_filter_to_webkit_regex("|https://example.com/a.js|") == "^https://example\\.com/a\\.js$",
          "prefix and suffix | anchors");
    check(dnr_url_filter_to_webkit_regex("/track?id=1+2(a)[b]") == "/track\\?id=1\\+2\\(a\\)\\[b\\]",
          "regex literal escaping");
}

void test_dnr_rules_translation() {
    const char *rules = R"JSON([
        {
            "id": 1,
            "priority": 10,
            "action": { "type": "allow" },
            "condition": {
                "urlFilter": "||good.example.com/ok.js",
                "resourceTypes": ["script"],
                "initiatorDomains": ["news.example.org", "*.partner.org"],
                "domainType": "thirdParty",
                "isUrlFilterCaseSensitive": true
            }
        },
        {
            "id": 2,
            "priority": 10,
            "action": { "type": "block" },
            "condition": {
                "urlFilter": "||example.com^",
                "excludedResourceTypes": ["main_frame", "sub_frame"],
                "excludedInitiatorDomains": ["trusted.org"],
                "domainType": "firstParty"
            }
        },
        {
            "id": 3,
            "priority": 5,
            "action": { "type": "upgradeScheme" },
            "condition": {
                "regexFilter": "^http://insecure\\.example\\.com/.*"
            }
        },
        {
            "id": 4,
            "action": {
                "type": "modifyHeaders",
                "requestHeaders": [{ "header": "Cookie", "operation": "remove" }]
            },
            "condition": { "urlFilter": "||tracker.example/" }
        },
        {
            "id": 5,
            "action": {
                "type": "modifyHeaders",
                "requestHeaders": [{ "header": "X-Custom", "operation": "set", "value": "1" }]
            },
            "condition": { "urlFilter": "||ignored.example/" }
        },
        {
            "id": 6,
            "action": { "type": "redirect", "redirect": { "url": "https://other.example" } },
            "condition": { "urlFilter": "||redirect.example/" }
        }
    ])JSON";

    size_t count = 0;
    std::string err;
    std::string webkit_json = dnr_rules_to_webkit_json(rules, &count, &err);
    check(err.empty(), "DNR translation succeeded without error");
    check(count == 4, "translated 4 supported rules and skipped 2 unsupported");

    g_autoptr(JSCContext) ctx = jsc_context_new();
    g_autoptr(JSCValue) arr = jsc_value_new_from_json(ctx, webkit_json.c_str());
    check(arr && jsc_value_is_array(arr), "output is valid JSON array");

    // Order must be: id 4 (priority 1, block-cookies), id 3 (priority 5, make-https),
    // id 2 (priority 10, block), id 1 (priority 10, ignore-previous-rules).
    g_autoptr(JSCValue) r0 = jsc_value_object_get_property_at_index(arr, 0);
    g_autoptr(JSCValue) r1 = jsc_value_object_get_property_at_index(arr, 1);
    g_autoptr(JSCValue) r2 = jsc_value_object_get_property_at_index(arr, 2);
    g_autoptr(JSCValue) r3 = jsc_value_object_get_property_at_index(arr, 3);

    g_autoptr(JSCValue) a0 = jsc_value_object_get_property(r0, "action");
    g_autoptr(JSCValue) a1 = jsc_value_object_get_property(r1, "action");
    g_autoptr(JSCValue) a2 = jsc_value_object_get_property(r2, "action");
    g_autoptr(JSCValue) a3 = jsc_value_object_get_property(r3, "action");

    check(json_prop_str(a0, "type") == "block-cookies", "priority 1 modifyHeaders Cookie remove -> block-cookies");
    check(json_prop_str(a1, "type") == "make-https", "priority 5 upgradeScheme -> make-https");
    check(json_prop_str(a2, "type") == "block", "priority 10 block comes before equal-priority allow");
    check(json_prop_str(a3, "type") == "ignore-previous-rules", "priority 10 allow comes after block");

    g_autoptr(JSCValue) t1 = jsc_value_object_get_property(r1, "trigger");
    check(json_prop_str(t1, "url-filter") == "^http://insecure\\.example\\.com/.*", "regexFilter passed directly");

    g_autoptr(JSCValue) t2 = jsc_value_object_get_property(r2, "trigger");
    g_autoptr(JSCValue) rtypes2 = jsc_value_object_get_property(t2, "resource-type");
    g_autoptr(JSCValue) unless2 = jsc_value_object_get_property(t2, "unless-domain");
    g_autoptr(JSCValue) load2 = jsc_value_object_get_property(t2, "load-type");
    g_autofree gchar *rtypes2_json = jsc_value_to_json(rtypes2, 0);
    g_autofree gchar *unless2_json = jsc_value_to_json(unless2, 0);
    g_autofree gchar *load2_json = jsc_value_to_json(load2, 0);
    check(std::string(rtypes2_json).find("\"document\"") == std::string::npos &&
              std::string(rtypes2_json).find("\"script\"") != std::string::npos,
          "excludedResourceTypes removes document while keeping script");
    check(std::string(unless2_json) == "[\"*trusted.org\"]", "excludedInitiatorDomains adds * prefix");
    check(std::string(load2_json) == "[\"first-party\"]", "firstParty -> first-party");

    g_autoptr(JSCValue) t3 = jsc_value_object_get_property(r3, "trigger");
    g_autoptr(JSCValue) if3 = jsc_value_object_get_property(t3, "if-domain");
    g_autoptr(JSCValue) load3 = jsc_value_object_get_property(t3, "load-type");
    g_autoptr(JSCValue) cs3 = jsc_value_object_get_property(t3, "url-filter-is-case-sensitive");
    g_autofree gchar *if3_json = jsc_value_to_json(if3, 0);
    g_autofree gchar *load3_json = jsc_value_to_json(load3, 0);
    check(std::string(if3_json) == "[\"*news.example.org\",\"*.partner.org\"]",
          "initiatorDomains prefixes non-wildcarded domains only");
    check(std::string(load3_json) == "[\"third-party\"]", "thirdParty -> third-party");
    check(cs3 && jsc_value_is_boolean(cs3) && jsc_value_to_boolean(cs3), "isUrlFilterCaseSensitive preserved");

    // Multi-ruleset merge test: dynamic allow (priority 2) vs static block (priority 1)
    std::string static_rs = R"([{"id":1,"priority":1,"action":{"type":"block"},"condition":{"urlFilter":"||ad.test^"}}])";
    std::string dynamic_rs = R"([{"id":2,"priority":2,"action":{"type":"allow"},"condition":{"urlFilter":"||ad.test/ok.js"}}])";
    size_t merged_count = 0;
    std::string merged_err;
    std::string merged = dnr_merge_and_translate({static_rs, dynamic_rs}, &merged_count, &merged_err);
    check(merged_err.empty() && merged_count == 2, "merge and translate two rulesets");
    g_autoptr(JSCValue) merged_arr = jsc_value_new_from_json(ctx, merged.c_str());
    g_autoptr(JSCValue) m0 = jsc_value_object_get_property_at_index(merged_arr, 0);
    g_autoptr(JSCValue) m1 = jsc_value_object_get_property_at_index(merged_arr, 1);
    g_autoptr(JSCValue) ma0 = jsc_value_object_get_property(m0, "action");
    g_autoptr(JSCValue) ma1 = jsc_value_object_get_property(m1, "action");
    check(json_prop_str(ma0, "type") == "block" && json_prop_str(ma1, "type") == "ignore-previous-rules",
          "merged rules sorted across rulesets by priority");

    // Invalid JSON error check
    auto expanded = dnr_rules_to_webkit_json(R"([
        {"id":1,"action":{"type":"redirect","redirect":{"transform":{"scheme":"https"}}},
         "condition":{"requestDomains":["a.example"]}},
        {"id":2,"action":{"type":"block"},"condition":{"requestMethods":["post"]}}
    ])", &count, &err);
    check(count == 1 && expanded.find("make-https") != std::string::npos &&
          expanded.find("example") != std::string::npos, "scheme transforms and scoped request domains");

    size_t bad_count = 99;
    std::string bad_err;
    std::string bad = dnr_rules_to_webkit_json("{not-an-array", &bad_count, &bad_err);
    check(bad.empty() && bad_count == 0 && !bad_err.empty(), "invalid JSON reports error");
}

void test_shortcut_parsing() {
    auto s1 = parse_extension_shortcut("Ctrl+Shift+Y");
    check(s1.valid && s1.keyval == 'y' && s1.modifiers == (4u | 1u), "Ctrl+Shift+Y");

    auto s2 = parse_extension_shortcut("Alt+Shift+P");
    check(s2.valid && s2.keyval == 'p' && s2.modifiers == (8u | 1u), "Alt+Shift+P");

    auto s3 = parse_extension_shortcut("Command+Shift+K");
    check(s3.valid && s3.keyval == 'k' && s3.modifiers == (4u | 1u), "Command+Shift+K");

    auto s4 = parse_extension_shortcut("MacCtrl+M");
    check(s4.valid && s4.keyval == 'm' && s4.modifiers == 4u, "MacCtrl+M");

    auto s5 = parse_extension_shortcut("Ctrl+F12");
    check(s5.valid && s5.keyval == 0xffc9u && s5.modifiers == 4u, "Ctrl+F12");

    check(!parse_extension_shortcut("").valid, "empty shortcut invalid");
    check(!parse_extension_shortcut("Shift+A").valid, "Shift+A without Ctrl/Alt invalid");
    check(!parse_extension_shortcut("Bogus+A").valid, "unknown modifier invalid");
    check(!parse_extension_shortcut("Ctrl+").valid, "missing key invalid");
}

void test_zip_extraction() {
    g_autofree gchar *tmp = g_dir_make_tmp("kite-zip-unit-XXXXXX", nullptr);
    check(tmp != nullptr, "create temp dir for zip tests");
    fs::path base(tmp);

    // 1. Root-level manifest.json
    fs::path root_zip = base / "root.zip";
    write_test_zip(root_zip, {
        {"manifest.json", R"({"name":"RootExt","version":"1.0","manifest_version":3})"},
        {"sub/hello.txt", "hi"},
    });
    std::string err;
    fs::path root_dest = base / "out_root";
    check(extract_extension_zip(root_zip.c_str(), root_dest.c_str(), err), "extract root manifest zip");
    check(fs::is_regular_file(root_dest / "manifest.json"), "root manifest.json exists");
    check(fs::is_regular_file(root_dest / "sub" / "hello.txt"), "nested file extracted");

    fs::path crx = base / "fixture.crx";
    std::ifstream zip(root_zip, std::ios::binary);
    std::ofstream(crx, std::ios::binary).write("Cr24\x03\0\0\0\x01\0\0\0x", 13) << zip.rdbuf();
    check(!extract_extension_zip(crx.c_str(), (base / "crx").c_str(), err),
          "reject unsigned fake CRX3 package");
    check(!fs::exists(base / "crx"), "unsigned CRX3 leaves no extracted files");
    std::ofstream(crx, std::ios::binary).write("Cr24\x03\0\0\0\xff\xff\xff\xffjunk", 16);
    check(!extract_extension_zip(crx.c_str(), (base / "bad-crx").c_str(), err), "reject oversized CRX3 header");

    // 2. Single-top-level-directory wrapped zip
    fs::path wrapped_zip = base / "wrapped.zip";
    write_test_zip(wrapped_zip, {
        {"my-ext/", "", 0040755u << 16, true},
        {"my-ext/manifest.json", R"({"name":"WrappedExt","version":"1.0","manifest_version":3})"},
        {"my-ext/popup.html", "<h1>Hi</h1>"},
    });
    fs::path wrapped_dest = base / "out_wrapped";
    bool wrapped_ok = extract_extension_zip(wrapped_zip.c_str(), wrapped_dest.c_str(), err);
    if (!wrapped_ok)
        std::fprintf(stderr, "wrapped err: %s\n", err.c_str());
    check(wrapped_ok, "extract wrapped zip");
    check(fs::is_regular_file(wrapped_dest / "manifest.json"), "wrapped manifest.json flattened");
    check(fs::is_regular_file(wrapped_dest / "popup.html"), "wrapped popup.html flattened");

    // 3. Reject path traversal
    fs::path trav_zip = base / "traversal.zip";
    write_test_zip(trav_zip, {
        {"manifest.json", "{}"},
        {"../escape.txt", "evil"},
    });
    fs::path trav_dest = base / "out_trav";
    check(!extract_extension_zip(trav_zip.c_str(), trav_dest.c_str(), err), "reject .. traversal");
    check(!fs::exists(base / "escape.txt"), "traversal did not write outside dest");

    // 4. Reject absolute path
    fs::path abs_zip = base / "abs.zip";
    write_test_zip(abs_zip, {
        {"/tmp/abs.txt", "evil"},
    });
    fs::path abs_dest = base / "out_abs";
    check(!extract_extension_zip(abs_zip.c_str(), abs_dest.c_str(), err), "reject absolute path");

    // 5. Reject symlink
    fs::path sym_zip = base / "symlink.zip";
    write_test_zip(sym_zip, {
        {"manifest.json", "{}"},
        {"link", "/etc/passwd", 0120777u << 16, false},
    });
    fs::path sym_dest = base / "out_sym";
    check(!extract_extension_zip(sym_zip.c_str(), sym_dest.c_str(), err), "reject symlink entry");

    // 6. Reject zip without manifest.json
    fs::path nomanifest_zip = base / "nomanifest.zip";
    write_test_zip(nomanifest_zip, {
        {"readme.txt", "no manifest here"},
    });
    fs::path nomanifest_dest = base / "out_nomanifest";
    check(!extract_extension_zip(nomanifest_zip.c_str(), nomanifest_dest.c_str(), err),
          "reject zip without manifest.json");

    std::error_code ec;
    fs::remove_all(base, ec);
}

} // namespace

int main() {
    test_url_filter_translation();
    test_dnr_rules_translation();
    test_shortcut_parsing();
    test_zip_extraction();

    if (failures) {
        std::fprintf(stderr, "%d extension DNR/zip test(s) failed\n", failures);
        return 1;
    }
    std::printf("extension DNR/zip tests passed\n");
    return 0;
}
