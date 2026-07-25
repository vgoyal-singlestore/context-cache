#pragma once

#include <map>
#include <string>

namespace cc::aws {

struct Credentials {
    std::string access_key_id;
    std::string secret_access_key;
    std::string session_token;   // optional; present when using STS/SSO
};

// Resolve creds from the standard AWS chain, in order:
//   1. AWS_ACCESS_KEY_ID / AWS_SECRET_ACCESS_KEY / AWS_SESSION_TOKEN env
//   2. AWS_PROFILE (or "default") in ~/.aws/credentials
//   3. TODO: IMDS for EC2 IAM roles — omit for now, negligible on dev boxes
// Throws if nothing resolves.
Credentials resolveCredentials();

// SigV4 signing for a single POST request. Adds the required headers to
// `headers` in place: Authorization, X-Amz-Date, X-Amz-Content-Sha256,
// X-Amz-Security-Token (if session_token present).
void signRequestV4(
    const Credentials& creds,
    const std::string& region,
    const std::string& service,        // "bedrock"
    const std::string& method,         // "POST"
    const std::string& host,           // e.g. "bedrock-runtime.us-east-1.amazonaws.com"
    const std::string& canonicalUri,   // path, URL-encoded
    const std::string& canonicalQuery, // "" for these calls
    const std::string& body,
    std::map<std::string, std::string>& headers);

// Small helpers exposed for testing.
std::string sha256Hex(const std::string& data);
std::string hmacSha256Hex(const std::string& key, const std::string& data);

}
