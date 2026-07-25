#include "aws_sigv4.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <vector>

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>

namespace cc::aws {

namespace {

std::string toHex(const unsigned char* buf, std::size_t n) {
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(n * 2);
    for (std::size_t i = 0; i < n; ++i) {
        out.push_back(kHex[(buf[i] >> 4) & 0xF]);
        out.push_back(kHex[buf[i] & 0xF]);
    }
    return out;
}

std::string trim(std::string s) {
    auto a = s.find_first_not_of(" \t\r\n");
    auto b = s.find_last_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    return s.substr(a, b - a + 1);
}

std::string toLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return s;
}

std::string envOr(const char* name, const char* fallback = "") {
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string(fallback);
}

std::string homeDir() {
    const char* h = std::getenv("HOME");
    return h ? std::string(h) : std::string("/root");
}

// Parse ~/.aws/credentials INI; return the section named `profile`.
Credentials readProfile(const std::string& profile) {
    Credentials out;
    std::ifstream f(homeDir() + "/.aws/credentials");
    if (!f) return out;

    std::string line;
    std::string current;
    bool in = false;
    while (std::getline(f, line)) {
        std::string t = trim(line);
        if (t.empty() || t[0] == '#' || t[0] == ';') continue;
        if (t.front() == '[' && t.back() == ']') {
            current = t.substr(1, t.size() - 2);
            in = (current == profile);
            continue;
        }
        if (!in) continue;
        auto eq = t.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(t.substr(0, eq));
        std::string v = trim(t.substr(eq + 1));
        if (k == "aws_access_key_id")     out.access_key_id = v;
        else if (k == "aws_secret_access_key") out.secret_access_key = v;
        else if (k == "aws_session_token") out.session_token = v;
    }
    return out;
}

// SSO-derived credentials live under ~/.aws/cli/cache/*.json when the user
// ran `aws sso login`. Not parsed here — the SDK default chain will
// materialize them into env vars via aws exec, or the user can `aws sts
// get-session-token`. We leave that as a documented setup step.

}

std::string sha256Hex(const std::string& data) {
    unsigned char out[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(data.data()),
           data.size(), out);
    return toHex(out, sizeof(out));
}

static std::vector<unsigned char> hmacSha256Raw(
    const unsigned char* key, std::size_t keyLen,
    const unsigned char* data, std::size_t dataLen) {
    unsigned int outLen = 0;
    std::vector<unsigned char> out(EVP_MAX_MD_SIZE);
    HMAC(EVP_sha256(), key, static_cast<int>(keyLen),
         data, dataLen, out.data(), &outLen);
    out.resize(outLen);
    return out;
}

std::string hmacSha256Hex(const std::string& key, const std::string& data) {
    auto raw = hmacSha256Raw(
        reinterpret_cast<const unsigned char*>(key.data()), key.size(),
        reinterpret_cast<const unsigned char*>(data.data()), data.size());
    return toHex(raw.data(), raw.size());
}

// Shell out to `aws configure export-credentials --format env`. This
// works for SSO-derived, assumed-role, IAM-role, and plain profile creds
// alike, which is why the AWS SDK does the same thing internally. It's
// slower than a direct file read but exactly matches the user's expected
// auth resolution.
static Credentials fromAwsCli() {
    Credentials c;
    FILE* p = popen("aws configure export-credentials --format env 2>/dev/null", "r");
    if (!p) return c;
    char buf[4096];
    while (std::fgets(buf, sizeof(buf), p)) {
        std::string line = trim(buf);
        // Lines look like: "export AWS_ACCESS_KEY_ID=..."
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = trim(line.substr(0, eq));
        std::string val = trim(line.substr(eq + 1));
        // Strip "export " prefix if present
        if (key.rfind("export ", 0) == 0) key = trim(key.substr(7));
        if (key == "AWS_ACCESS_KEY_ID")     c.access_key_id = val;
        else if (key == "AWS_SECRET_ACCESS_KEY") c.secret_access_key = val;
        else if (key == "AWS_SESSION_TOKEN") c.session_token = val;
    }
    pclose(p);
    return c;
}

Credentials resolveCredentials() {
    Credentials c;
    // 1. Env vars.
    c.access_key_id     = envOr("AWS_ACCESS_KEY_ID");
    c.secret_access_key = envOr("AWS_SECRET_ACCESS_KEY");
    c.session_token     = envOr("AWS_SESSION_TOKEN");
    if (!c.access_key_id.empty() && !c.secret_access_key.empty()) {
        return c;
    }
    // 2. Named profile in ~/.aws/credentials.
    std::string profile = envOr("AWS_PROFILE", "default");
    c = readProfile(profile);
    if (!c.access_key_id.empty() && !c.secret_access_key.empty()) {
        return c;
    }
    // 3. Delegate to `aws configure export-credentials`. This handles SSO,
    // assume-role, IAM-role, and unusually-named profile sections that our
    // simple INI reader doesn't understand.
    c = fromAwsCli();
    if (!c.access_key_id.empty() && !c.secret_access_key.empty()) {
        return c;
    }
    throw std::runtime_error(
        "no AWS credentials found (env, ~/.aws/credentials profile '" +
        profile + "', or `aws configure export-credentials`); "
        "run `aws configure` or `aws sso login` first");
}

void signRequestV4(
    const Credentials& creds,
    const std::string& region,
    const std::string& service,
    const std::string& method,
    const std::string& host,
    const std::string& canonicalUri,
    const std::string& canonicalQuery,
    const std::string& body,
    std::map<std::string, std::string>& headers) {

    // ISO8601 basic form: YYYYMMDD'T'HHMMSS'Z' (UTC).
    std::time_t now = std::time(nullptr);
    std::tm gmt{};
    gmtime_r(&now, &gmt);
    char amzDate[32]; std::strftime(amzDate, sizeof(amzDate), "%Y%m%dT%H%M%SZ", &gmt);
    char dateStamp[16]; std::strftime(dateStamp, sizeof(dateStamp), "%Y%m%d", &gmt);

    std::string payloadHash = sha256Hex(body);

    // Required headers for SigV4. Existing entries in `headers` are kept
    // and included in the signed set.
    headers["host"] = host;
    headers["x-amz-date"] = amzDate;
    headers["x-amz-content-sha256"] = payloadHash;
    if (!creds.session_token.empty()) {
        headers["x-amz-security-token"] = creds.session_token;
    }

    // Canonical headers: sorted by lowercase name, trimmed values.
    std::map<std::string, std::string> canonHeaders;
    for (const auto& [k, v] : headers) canonHeaders[toLower(k)] = trim(v);

    std::string canonicalHeaders;
    std::string signedHeaders;
    for (const auto& [k, v] : canonHeaders) {
        canonicalHeaders += k + ":" + v + "\n";
        if (!signedHeaders.empty()) signedHeaders += ";";
        signedHeaders += k;
    }

    std::string canonicalRequest =
        method + "\n" +
        canonicalUri + "\n" +
        canonicalQuery + "\n" +
        canonicalHeaders + "\n" +
        signedHeaders + "\n" +
        payloadHash;

    std::string credentialScope =
        std::string(dateStamp) + "/" + region + "/" + service + "/aws4_request";
    std::string stringToSign =
        "AWS4-HMAC-SHA256\n" +
        std::string(amzDate) + "\n" +
        credentialScope + "\n" +
        sha256Hex(canonicalRequest);

    // Derived signing key.
    auto kDate    = hmacSha256Raw(
        reinterpret_cast<const unsigned char*>(("AWS4" + creds.secret_access_key).data()),
        4 + creds.secret_access_key.size(),
        reinterpret_cast<const unsigned char*>(dateStamp),
        std::strlen(dateStamp));
    auto kRegion  = hmacSha256Raw(kDate.data(),   kDate.size(),
        reinterpret_cast<const unsigned char*>(region.data()),  region.size());
    auto kService = hmacSha256Raw(kRegion.data(), kRegion.size(),
        reinterpret_cast<const unsigned char*>(service.data()), service.size());
    auto kSigning = hmacSha256Raw(kService.data(), kService.size(),
        reinterpret_cast<const unsigned char*>("aws4_request"), 12);
    auto sig = hmacSha256Raw(kSigning.data(), kSigning.size(),
        reinterpret_cast<const unsigned char*>(stringToSign.data()),
        stringToSign.size());
    std::string signatureHex = toHex(sig.data(), sig.size());

    std::string authHeader =
        "AWS4-HMAC-SHA256 Credential=" + creds.access_key_id + "/" + credentialScope +
        ", SignedHeaders=" + signedHeaders +
        ", Signature=" + signatureHex;
    headers["Authorization"] = authHeader;
}

}
