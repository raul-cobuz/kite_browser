#pragma once

#include <string>
#include <vector>

// Extensible site-specific extraction rule for Reader Mode.
struct ReaderSiteRule {
    const char *host_suffix;      // Matched against lowercase hostname (exact or subdomain).
    const char *content_selector; // Primary CSS selector for article content.
    const char *title_selector;   // Optional CSS selector for article title.
    const char *remove_selector;  // Extra site-specific elements to strip before display.
};

const std::vector<ReaderSiteRule> &reader_site_rules();
const ReaderSiteRule *reader_match_rule(const std::string &host);

// Serializes the rule table as a safe JavaScript array literal for Reader Mode injection.
std::string reader_rules_to_js_array();
