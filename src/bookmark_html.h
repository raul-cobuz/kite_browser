#pragma once

#include <string>
#include <vector>

struct BookmarkNode {
    std::string title;
    std::string url; // Empty for a folder.
    std::vector<BookmarkNode> children;
    bool duplicate = false; // Used by the import preview.
};

struct BookmarkImport {
    std::vector<BookmarkNode> nodes;
    size_t new_bookmarks = 0;
    size_t duplicates = 0;
    size_t unsupported = 0;
    size_t folders = 0;
    std::vector<std::string> errors;
};

struct BookmarkExportReport {
    size_t exported_bookmarks = 0;
    size_t exported_folders = 0;
};

bool bookmark_html_preview(const char *filename, BookmarkImport &preview, std::string &error);
bool bookmark_html_import(const BookmarkImport &preview, size_t &added, std::string &error);
std::vector<BookmarkNode> bookmark_tree();
bool bookmark_html_export(const char *filename, std::string &error);
bool bookmark_html_export(const char *filename, BookmarkExportReport &report, std::string &error);
