#include "jira_parser.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <unordered_set>

namespace cc {

namespace {

const std::unordered_set<std::string>& stopwords() {
    static const std::unordered_set<std::string> s = {
        "the","a","an","and","or","but","if","then","else","for","of","on","in",
        "to","from","by","with","without","as","at","is","are","was","were","be",
        "been","being","do","does","did","done","have","has","had","not","no",
        "this","that","these","those","it","its","we","you","they","he","she",
        "so","than","also","only","just","some","any","all","can","cannot",
        "could","should","would","will","may","might","must","when","where",
        "which","who","whom","how","why","what","because","about","into","over",
        "under","after","before","between","during","while","against","new","old"
    };
    return s;
}

// SQL keywords are terrible retrieval signals in a MemSQL repo — matching
// "CREATE" or "TABLE" or "NULL" surfaces tens of thousands of chunks. We
// drop them from identifier and keyword extraction. Case-insensitive lookup
// against the uppercase form (which is how the identifier regex captures
// them).
const std::unordered_set<std::string>& sqlKeywords() {
    static const std::unordered_set<std::string> s = {
        "SELECT","FROM","WHERE","JOIN","INNER","OUTER","LEFT","RIGHT","FULL",
        "GROUP","ORDER","HAVING","LIMIT","OFFSET","UNION","INTERSECT","EXCEPT",
        "INSERT","INTO","VALUES","UPDATE","SET","DELETE","MERGE",
        "CREATE","ALTER","DROP","TABLE","INDEX","VIEW","DATABASE","SCHEMA",
        "PROCEDURE","FUNCTION","TRIGGER","EVENT","USER","ROLE","GRANT","REVOKE",
        "NULL","TRUE","FALSE","AND","OR","NOT","IN","IS","LIKE","BETWEEN",
        "EXISTS","CASE","WHEN","THEN","ELSE","END","AS","ON","BY","DESC","ASC",
        "DISTINCT","ALL","ANY","SOME","INTERVAL","CURRENT","DEFAULT",
        "PRIMARY","FOREIGN","KEY","UNIQUE","CONSTRAINT","REFERENCES","CHECK",
        "INT","BIGINT","SMALLINT","TINYINT","DECIMAL","NUMERIC","FLOAT",
        "DOUBLE","REAL","VARCHAR","CHAR","TEXT","LONGTEXT","BLOB","DATE",
        "TIME","TIMESTAMP","DATETIME","YEAR","JSON","BOOL","BOOLEAN","ARRAY",
        "COMMIT","ROLLBACK","BEGIN","START","TRANSACTION","SAVEPOINT",
        "MEMSQL","SINGLESTORE","SHOW","USE","EXPLAIN","DESCRIBE",
        // Standalone jargon that gets uppercase-mentioned in Jiras but
        // matches thousands of chunks in a SQL engine's source. These
        // aren't SQL keywords per se, just noisy bare tokens.
        "SQL","DDL","DML","DQL","API","RPC","URL","URI","UI","CLI",
        "DB","OS","IO","HTTP","JSON","XML","CSV","UTF","ASCII","ID"
    };
    return s;
}

void toLower(std::string& s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return std::tolower(c); });
}

void dedupePreservingOrder(std::vector<std::string>& v) {
    std::unordered_set<std::string> seen;
    auto it = std::remove_if(v.begin(), v.end(), [&](const std::string& s) {
        return !seen.insert(s).second;
    });
    v.erase(it, v.end());
}

void collectMatches(const std::string& text, const std::regex& re,
                    std::vector<std::string>& out, std::size_t group = 0) {
    auto begin = std::sregex_iterator(text.begin(), text.end(), re);
    auto end = std::sregex_iterator();
    for (auto it = begin; it != end; ++it) {
        out.push_back((*it)[group].str());
    }
}

}

JiraTask JiraParser::parseFile(const std::filesystem::path& path) const {
    std::ifstream f(path);
    if (!f) throw std::runtime_error("cannot open jira file: " + path.string());
    std::ostringstream ss;
    ss << f.rdbuf();
    return parseText(ss.str());
}

JiraTask JiraParser::parseText(const std::string& text) const {
    JiraTask t;
    t.raw_text = text;

    // title = first non-empty line, description = rest
    {
        std::istringstream is(text);
        std::string line;
        while (std::getline(is, line)) {
            std::string trimmed = line;
            std::size_t start = trimmed.find_first_not_of(" \t\r");
            if (start == std::string::npos) continue;
            trimmed = trimmed.substr(start);
            if (trimmed.empty()) continue;
            t.title = trimmed;
            std::ostringstream rest;
            rest << is.rdbuf();
            t.description = rest.str();
            break;
        }
    }

    // backtick-enclosed identifiers: `foo`, `Foo::bar`
    collectMatches(text, std::regex("`([^`\\n]{1,128})`"), t.identifiers, 1);

    // double-quoted phrases (short: 3–120 chars)
    collectMatches(text, std::regex("\"([^\"\\n]{3,120})\""), t.phrases, 1);

    // Jira keys like ABC-1234
    collectMatches(text, std::regex("\\b([A-Z][A-Z0-9]{1,9}-\\d+)\\b"),
                   t.jira_keys, 1);

    // UPPERCASE_CONSTANTS
    collectMatches(text, std::regex("\\b([A-Z][A-Z0-9_]{2,63})\\b"),
                   t.identifiers, 1);

    // CamelCase (must have a lowercase then an uppercase)
    collectMatches(text, std::regex("\\b([A-Z][a-z0-9]+(?:[A-Z][a-zA-Z0-9]*)+)\\b"),
                   t.identifiers, 1);

    // snake_case (must contain an underscore, mix of letters/digits)
    collectMatches(text, std::regex("\\b([a-z][a-z0-9]*(?:_[a-z0-9]+)+)\\b"),
                   t.identifiers, 1);

    // Namespace-qualified names A::B::c
    collectMatches(text,
                   std::regex("\\b([A-Za-z_][A-Za-z0-9_]*(?:::[A-Za-z_][A-Za-z0-9_]*)+)\\b"),
                   t.identifiers, 1);

    // Source filenames
    collectMatches(text,
                   std::regex("\\b([A-Za-z_][A-Za-z0-9_./-]*\\.(?:c|cc|cpp|cxx|h|hh|hpp))\\b"),
                   t.identifiers, 1);

    // Error strings — heuristic: quoted strings containing "error", "failed", "cannot"
    for (const auto& p : t.phrases) {
        std::string lp = p;
        toLower(lp);
        if (lp.find("error") != std::string::npos ||
            lp.find("failed") != std::string::npos ||
            lp.find("cannot") != std::string::npos ||
            lp.find("assert") != std::string::npos ||
            lp.find("exception") != std::string::npos) {
            t.error_messages.push_back(p);
        }
    }

    // keywords: split description on non-word, drop stopwords, keep len>=4
    {
        std::string body = t.title + " " + t.description;
        std::string cur;
        for (char c : body) {
            if (std::isalnum(static_cast<unsigned char>(c)) || c == '_') {
                cur.push_back(c);
            } else {
                if (cur.size() >= 4) {
                    std::string lc = cur;
                    toLower(lc);
                    if (!stopwords().count(lc)) t.keywords.push_back(lc);
                }
                cur.clear();
            }
        }
        if (cur.size() >= 4) {
            std::string lc = cur;
            toLower(lc);
            if (!stopwords().count(lc)) t.keywords.push_back(lc);
        }
    }

    // Drop SQL-keyword noise so retrieval doesn't drown in matches for
    // CREATE/TABLE/NULL/etc. against a SQL engine's source.
    auto dropSqlKeyword = [](const std::string& s) {
        std::string up = s;
        std::transform(up.begin(), up.end(), up.begin(),
                       [](unsigned char c) { return std::toupper(c); });
        return sqlKeywords().count(up) > 0;
    };
    t.identifiers.erase(
        std::remove_if(t.identifiers.begin(), t.identifiers.end(),
                       dropSqlKeyword),
        t.identifiers.end());
    t.keywords.erase(
        std::remove_if(t.keywords.begin(), t.keywords.end(),
                       dropSqlKeyword),
        t.keywords.end());

    dedupePreservingOrder(t.identifiers);
    dedupePreservingOrder(t.phrases);
    dedupePreservingOrder(t.error_messages);
    dedupePreservingOrder(t.keywords);
    dedupePreservingOrder(t.jira_keys);

    return t;
}

}
