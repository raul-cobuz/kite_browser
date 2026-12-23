#include "reader_rules.h"

#include <glib.h>

#include <cctype>

namespace {

std::string lower_host(const std::string &host) {
    std::string out = host;
    for (char &c : out)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    while (!out.empty() && out.back() == '.')
        out.pop_back();
    return out;
}

std::string js_escape(const char *s) {
    if (!s)
        return "";
    std::string out;
    for (const char *p = s; *p; ++p) {
        switch (*p) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        default: out += *p; break;
        }
    }
    return out;
}

} // namespace

const std::vector<ReaderSiteRule> &reader_site_rules() {
    static const std::vector<ReaderSiteRule> kRules = {
        {
            "wikipedia.org",
            "#mw-content-text .mw-parser-output",
            "#firstHeading",
            ".mw-editsection, .navbox, .vertical-navbox, .sistersitebox, .mbox-small, .reference, .reflist, #toc, .toc, .hatnote, .shortdescription"
        },
        {
            "github.com",
            "article.markdown-body, .markdown-body",
            "h1, .gh-header-title",
            ".anchor, .zeroclipboard-container, .markdown-heading .anchor"
        },
        {
            "medium.com",
            "article",
            "h1",
            "[data-testid=\"audioPlayButton\"], [aria-label=\"responses\"], footer"
        },
        {
            "substack.com",
            ".available-content, .body.markup, article",
            "h1.post-title, h1",
            ".subscription-widget-wrap, .subscribe-widget, .post-ufi, .captioned-button-wrap"
        },
        {
            "stackoverflow.com",
            "#question .js-post-body, .s-prose",
            "#question-header h1",
            ".js-post-menu, .comments, .post-signature"
        },
        {
            "developer.mozilla.org",
            "article.main-page-content, main article",
            "h1",
            ".bc-table-container, .metadata, .article-footer"
        },
        {
            "bbc.com",
            "article, main",
            "h1",
            "[data-component=\"links-block\"], [data-component=\"tag-list\"], [data-component=\"include-block\"]"
        },
        {
            "bbc.co.uk",
            "article, main",
            "h1",
            "[data-component=\"links-block\"], [data-component=\"tag-list\"], [data-component=\"include-block\"]"
        },
        {
            "arstechnica.com",
            ".article-content, article",
            "h1",
            ".gallery-wrapper, .related-stories, .article-social"
        },
        {
            "dev.to",
            "#article-body, .crayons-article__body",
            "h1",
            ".article-actions, .ltag__user, .crayons-article__actions"
        },
        {
            "reddit.com",
            "shreddit-post [slot=\"text-body\"], [data-test-id=\"post-content\"], article",
            "h1",
            "shreddit-comment-action-row, faceplate-tracker"
        },
        {
            "news.ycombinator.com",
            ".fatitem, .comment-tree",
            ".titleline a",
            ".votelinks, .reply"
        },
    };
    return kRules;
}

const ReaderSiteRule *reader_match_rule(const std::string &host) {
    std::string h = lower_host(host);
    if (h.empty())
        return nullptr;
    for (const auto &rule : reader_site_rules()) {
        std::string suf = lower_host(rule.host_suffix ? rule.host_suffix : "");
        if (suf.empty())
            continue;
        if (h == suf)
            return &rule;
        if (h.size() > suf.size() &&
            h.compare(h.size() - suf.size(), suf.size(), suf) == 0 &&
            h[h.size() - suf.size() - 1] == '.') {
            return &rule;
        }
    }
    return nullptr;
}

std::string reader_rules_to_js_array() {
    std::string js = "[";
    const auto &rules = reader_site_rules();
    for (size_t i = 0; i < rules.size(); ++i) {
        if (i > 0)
            js += ",";
        js += "{\"host\":\"" + js_escape(rules[i].host_suffix) + "\","
              "\"content\":\"" + js_escape(rules[i].content_selector) + "\","
              "\"title\":\"" + js_escape(rules[i].title_selector) + "\","
              "\"remove\":\"" + js_escape(rules[i].remove_selector) + "\"}";
    }
    js += "]";
    return js;
}
