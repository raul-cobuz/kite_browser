#include "bookmark_html.h"

#include <gio/gio.h>
#include <libxml/HTMLparser.h>

#include <algorithm>
#include <climits>
#include <memory>
#include <utility>
#include <unordered_map>
#include <unordered_set>

#include "history.h"

namespace {

bool is_tag(const xmlNode *node, const char *name) {
    return node->type == XML_ELEMENT_NODE && xmlStrEqual(node->name, BAD_CAST name);
}

std::string xml_text(xmlChar *raw) {
    std::string text = raw ? reinterpret_cast<const char *>(raw) : "";
    xmlFree(raw);
    return text;
}

bool supported_url(const std::string &url) {
    if (url.find_first_of("\r\n\t") != std::string::npos)
        return false;
    g_autoptr(GUri) uri = g_uri_parse(url.c_str(), G_URI_FLAGS_NONE, nullptr);
    if (!uri)
        return false;
    const char *scheme = g_uri_get_scheme(uri);
    const char *host = g_uri_get_host(uri);
    if (g_strcmp0(scheme, "http") == 0 || g_strcmp0(scheme, "https") == 0)
        return host && *host;
    const char *path = g_uri_get_path(uri);
    return g_strcmp0(scheme, "file") == 0 && path && path[0] == '/';
}

struct PreviewParser {
    BookmarkImport &preview;
    std::unordered_set<std::string> seen;
    bool found_list = false;

    // HTML parsers can put the DL beside the DT or under it. A pending
    // heading claims the next DL in document order within its parent list.
    void read(xmlNode *first, std::vector<BookmarkNode> &nodes, BookmarkNode *&pending, bool in_list) {
        for (auto *node = first; node; node = node->next) {
            if (is_tag(node, "dl")) {
                found_list = true;
                auto *folder = pending;
                pending = nullptr;
                BookmarkNode *child_pending = nullptr;
                read(node->children, folder ? folder->children : nodes, child_pending, true);
            } else if (in_list && is_tag(node, "h3")) {
                std::string title = xml_text(xmlNodeGetContent(node));
                nodes.push_back({title.empty() ? "Untitled folder" : title, {}, {}});
                pending = &nodes.back();
                ++preview.folders;
            } else if (in_list && is_tag(node, "a")) {
                pending = nullptr;
                std::string url = xml_text(xmlGetProp(node, BAD_CAST "href"));
                if (!supported_url(url)) {
                    ++preview.unsupported;
                    if (preview.errors.size() < 20)
                        preview.errors.push_back("Unsupported URL: " + (url.empty() ? "(empty)" : url));
                    continue;
                }
                std::string title = xml_text(xmlNodeGetContent(node));
                bool duplicate = !seen.insert(url).second;
                nodes.push_back({title.empty() ? url : title, std::move(url), {}, duplicate});
                if (duplicate)
                    ++preview.duplicates;
                else
                    ++preview.new_bookmarks;
            } else if (node->children && !is_tag(node, "script") && !is_tag(node, "style")) {
                read(node->children, nodes, pending, in_list);
            }
        }
    }
};

bool import_nodes(const std::vector<BookmarkNode> &nodes, gint64 folder_id, size_t &added) {
    std::unordered_map<std::string, int> occurrences;
    for (const auto &node : nodes) {
        if (node.url.empty()) {
            gint64 id = bookmark_folder_ensure(folder_id, node.title, occurrences[node.title]++);
            if (!id || !import_nodes(node.children, id, added))
                return false;
        } else if (!node.duplicate && !bookmark_exists(node.url.c_str())) {
            if (!bookmark_add(node.url.c_str(), node.title.c_str(), folder_id))
                return false;
            ++added;
        }
    }
    return true;
}

std::string escape_html(const std::string &text) {
    g_autofree gchar *escaped = g_markup_escape_text(text.c_str(), text.size());
    return escaped;
}

void export_nodes(const std::vector<BookmarkNode> &nodes, std::string &html, unsigned depth) {
    std::string indent(depth * 4, ' ');
    html += indent + "<DL><p>\n";
    for (const auto &node : nodes) {
        if (node.url.empty()) {
            html += indent + "    <DT><H3>" + escape_html(node.title) + "</H3>\n";
            export_nodes(node.children, html, depth + 1);
        } else {
            html += indent + "    <DT><A HREF=\"" + escape_html(node.url) + "\">" +
                    escape_html(node.title) + "</A>\n";
        }
    }
    html += indent + "</DL><p>\n";
}

} // namespace

bool bookmark_html_preview(const char *filename, BookmarkImport &preview, std::string &error) {
    preview = {};
    if (!history_is_ready()) {
        error = "The bookmark database is unavailable.";
        return false;
    }

    g_autoptr(GFile) file = g_file_new_for_path(filename);
    g_autoptr(GError) read_error = nullptr;
    g_autoptr(GFileInputStream) stream = g_file_read(file, nullptr, &read_error);
    if (!stream) {
        error = read_error->message;
        return false;
    }
    std::string html;
    char buffer[8192];
    gssize count;
    while ((count = g_input_stream_read(G_INPUT_STREAM(stream), buffer, sizeof(buffer), nullptr, &read_error)) > 0) {
        if (static_cast<size_t>(count) > INT_MAX - html.size()) {
            error = "The bookmark file is too large for the HTML parser.";
            return false;
        }
        html.append(buffer, count);
    }
    if (count < 0) {
        error = read_error->message;
        return false;
    }

    const char *encoding = g_utf8_validate(html.data(), html.size(), nullptr) ? "UTF-8" : nullptr;
    std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)> document(
        htmlReadMemory(html.data(), static_cast<int>(html.size()), nullptr, encoding,
                       HTML_PARSE_NONET | HTML_PARSE_NOERROR | HTML_PARSE_NOWARNING),
        xmlFreeDoc);
    if (!document) {
        error = "Could not read the bookmark HTML file.";
        return false;
    }

    PreviewParser parser{preview, {}};
    for (const auto &bookmark : bookmarks_list())
        parser.seen.insert(bookmark.url);

    BookmarkNode *pending = nullptr;
    parser.read(xmlDocGetRootElement(document.get()), preview.nodes, pending, false);
    if (!parser.found_list) {
        error = "This file does not contain a browser bookmark list.";
        return false;
    }
    return true;
}

bool bookmark_html_import(const BookmarkImport &preview, size_t &added, std::string &error) {
    added = 0;
    if (history_transaction_begin()) {
        size_t imported = 0;
        if (import_nodes(preview.nodes, 0, imported) && history_transaction_commit()) {
            added = imported;
            return true;
        }
        history_transaction_rollback();
    }
    error = "Could not save the imported bookmarks.";
    return false;
}

std::vector<BookmarkNode> bookmark_tree() {
    std::unordered_map<gint64, std::vector<BookmarkNode>> bookmarks;
    for (const auto &entry : bookmarks_list())
        bookmarks[entry.folder_id].push_back({entry.title.empty() ? entry.url : entry.title, entry.url, {}});

    // Folders are created after their parents. Reverse each folder suffix
    // after assembling it bottom-up to keep siblings in insertion order.
    auto finish_children = [](std::vector<BookmarkNode> &nodes) {
        auto first_folder = std::find_if(nodes.begin(), nodes.end(),
                                         [](const BookmarkNode &node) { return node.url.empty(); });
        std::reverse(first_folder, nodes.end());
    };
    auto folders = bookmark_folders_list();
    for (auto it = folders.rbegin(); it != folders.rend(); ++it) {
        auto children = std::move(bookmarks[it->id]);
        finish_children(children);
        bookmarks[it->parent_id].push_back({it->name, {}, std::move(children)});
    }
    finish_children(bookmarks[0]);
    return std::move(bookmarks[0]);
}

void count_export_nodes(const std::vector<BookmarkNode> &nodes, BookmarkExportReport &report) {
    for (const auto &node : nodes) {
        if (node.url.empty()) {
            ++report.exported_folders;
            count_export_nodes(node.children, report);
        } else {
            ++report.exported_bookmarks;
        }
    }
}

bool bookmark_html_export(const char *filename, BookmarkExportReport &report, std::string &error) {
    report = {};
    if (!history_is_ready()) {
        error = "The bookmark database is unavailable.";
        return false;
    }

    auto tree = bookmark_tree();
    count_export_nodes(tree, report);
    std::string html = "<!DOCTYPE NETSCAPE-Bookmark-file-1>\n"
                       "<META HTTP-EQUIV=\"Content-Type\" CONTENT=\"text/html; charset=UTF-8\">\n"
                       "<TITLE>Bookmarks</TITLE>\n<H1>Bookmarks</H1>\n";
    export_nodes(tree, html, 0);

    g_autoptr(GError) write_error = nullptr;
    if (!g_file_set_contents_full(filename, html.data(), html.size(), G_FILE_SET_CONTENTS_CONSISTENT,
                                  0600, &write_error)) {
        error = write_error->message;
        return false;
    }
    return true;
}

bool bookmark_html_export(const char *filename, std::string &error) {
    BookmarkExportReport report;
    return bookmark_html_export(filename, report, error);
}
