#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace cc {

struct JiraTask {
    std::string title;
    std::string description;
    std::string raw_text;
    std::vector<std::string> identifiers;
    std::vector<std::string> phrases;
    std::vector<std::string> error_messages;
    std::vector<std::string> keywords;
    std::vector<std::string> jira_keys;
};

class JiraParser {
public:
    JiraTask parseFile(const std::filesystem::path& path) const;
    JiraTask parseText(const std::string& text) const;
};

}
