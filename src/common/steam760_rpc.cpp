#include "steam760_rpc.h"

#include "protobuf.h"

#include <algorithm>
#include <limits>
#include <string>

namespace Steam760 {
namespace {

using Bytes = std::span<const uint8_t>;

// Raw spans preserve every field not deliberately changed, including unknown
// fixed32/fixed64 fields and non-canonical (but valid) varint encodings.
struct Field {
    uint32_t number;
    uint8_t wire;
    uint64_t integer;
    Bytes raw;
    Bytes value;
};

bool ReadVarint(Bytes bytes, size_t& position, uint64_t& value) {
    value = 0;
    for (unsigned i = 0; i < 10; ++i) {
        if (position == bytes.size()) return false;
        const uint8_t byte = bytes[position++];
        if (i == 9 && byte > 1) return false;
        value |= uint64_t(byte & 0x7f) << (7 * i);
        if ((byte & 0x80) == 0) return true;
    }
    return false;
}

// Validate at the native-protobuf boundary. Unsupported groups are rejected;
// never forward a successfully parsed prefix of an incomplete message.
bool Parse(Bytes bytes, std::vector<Field>& fields) {
    size_t position = 0;
    while (position < bytes.size()) {
        const size_t start = position;
        uint64_t tag = 0;
        if (!ReadVarint(bytes, position, tag) || (tag >> 3) == 0 ||
            (tag >> 3) > 0x1fffffff) return false;
        Field field{static_cast<uint32_t>(tag >> 3), static_cast<uint8_t>(tag & 7), 0, {}, {}};
        switch (field.wire) {
        case 0:
            if (!ReadVarint(bytes, position, field.integer)) return false;
            break;
        case 1:
        case 5: {
            const size_t length = field.wire == 1 ? 8 : 4;
            if (length > bytes.size() - position) return false;
            field.value = bytes.subspan(position, length);
            position += length;
            break;
        }
        case 2: {
            uint64_t length = 0;
            if (!ReadVarint(bytes, position, length) || length > bytes.size() - position)
                return false;
            field.value = bytes.subspan(position, static_cast<size_t>(length));
            position += static_cast<size_t>(length);
            break;
        }
        default:
            return false;
        }
        field.raw = bytes.subspan(start, position - start);
        fields.push_back(field);
    }
    return true;
}

void Append(std::vector<uint8_t>& out, Bytes bytes) {
    out.insert(out.end(), bytes.begin(), bytes.end());
}

void WriteVarint(std::vector<uint8_t>& out, uint32_t number, uint64_t value) {
    PB::Writer writer;
    writer.WriteVarint(number, value);
    Append(out, writer.Data());
}

void WriteBytes(std::vector<uint8_t>& out, uint32_t number, Bytes value) {
    PB::Writer writer;
    writer.WriteBytes(number, value.data(), value.size());
    Append(out, writer.Data());
}

void WriteString(std::vector<uint8_t>& out, uint32_t number, std::string_view value) {
    WriteBytes(out, number, {reinterpret_cast<const uint8_t*>(value.data()), value.size()});
}

std::string_view String(Bytes bytes) {
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

const Field* Last(const std::vector<Field>& fields, uint32_t number) {
    for (auto it = fields.rbegin(); it != fields.rend(); ++it)
        if (it->number == number) return &*it;
    return nullptr;
}

bool HasWire(const std::vector<Field>& fields, uint32_t number, uint8_t wire) {
    for (const auto& field : fields)
        if (field.number == number && field.wire != wire) return false;
    return true;
}

std::string Namespace(uint32_t appId) {
    return std::string(kFileRoot) + std::to_string(appId) + "/";
}

struct Method {
    std::string_view name;
    uint32_t appField;
    uint32_t filenameField;
    bool batch = false;
    uint32_t sharingField = 0;
};

// Field identities follow steammessages_cloud.steamclient.proto. The legacy
// GetUploadServerInfo request has only appid=1 (ValvePython/steam schema).
constexpr Method kMethods[] = {
    {"Cloud.GetAppFileChangelist", 1, 0},
    {"Cloud.EnumerateUserFiles", 1, 0},
    {"Cloud.ClientGetAppQuotaUsage", 1, 0},
    {"Cloud.BeginHTTPUpload", 1, 3, false, 5},
    {"Cloud.ClientFileDownload", 1, 2},
    {"Cloud.ClientBeginFileUpload", 1, 6, false, 11},
    {"Cloud.GetUploadServerInfo", 1, 0},
    {"Cloud.CommitHTTPUpload", 2, 4},
    {"Cloud.ClientCommitFileUpload", 2, 4},
    {"Cloud.ClientDeleteFile", 1, 2},
    {"Cloud.Delete", 2, 1},
    {"Cloud.BeginAppUploadBatch", 1, 0, true},
    {"Cloud.CompleteAppUploadBatch", 1, 0},
    {"Cloud.CompleteAppUploadBatchBlocking", 1, 0},
    {"Cloud.SignalAppLaunchIntent", 1, 0},
    {"Cloud.SuspendAppSession", 1, 0},
    {"Cloud.ResumeAppSession", 1, 0},
    {"Cloud.SignalAppExitSyncDone", 1, 0},
    {"Cloud.ClientConflictResolution", 1, 0},
};

std::string_view BaseMethod(std::string_view method) {
    return method.substr(0, method.find('#'));
}

const Method* FindMethod(std::string_view method) {
    method = BaseMethod(method);
    for (const auto& candidate : kMethods)
        if (candidate.name == method) return &candidate;
    return nullptr;
}

bool ReplaceInteger(const std::vector<Field>& fields, uint32_t number, uint64_t value,
                    std::vector<uint8_t>& out) {
    if (!HasWire(fields, number, 0)) return false;
    for (const auto& field : fields) {
        if (field.number == number) WriteVarint(out, number, value);
        else Append(out, field.raw);
    }
    return true;
}

bool RewriteChangelist(uint32_t appId, const std::vector<Field>& fields,
                      std::vector<uint8_t>& out) {
    if (!HasWire(fields, 2, 2) || !HasWire(fields, 4, 2)) return false;
    const std::string nameSpace = Namespace(appId);
    std::vector<std::string_view> originalPrefixes;
    for (const auto& field : fields)
        if (field.number == 4) originalPrefixes.push_back(String(field.value));

    std::vector<std::string> prefixes;
    for (const auto& field : fields) {
        if (field.number == 4) continue;
        if (field.number != 2) {
            Append(out, field.raw);
            continue;
        }
        std::vector<Field> file;
        if (!Parse(field.value, file) || !HasWire(file, 1, 2) || !HasWire(file, 7, 0))
            return false;
        const auto* name = Last(file, 1);
        const auto* index = Last(file, 7);
        const uint64_t prefixIndex = index ? index->integer : 0;
        if (!name) return false;
        std::string fullName;
        if (!originalPrefixes.empty()) {
            if (prefixIndex >= originalPrefixes.size()) return false;
            fullName = originalPrefixes[static_cast<size_t>(prefixIndex)];
        } else if (index && prefixIndex != 0) {
            return false;
        }
        fullName += String(name->value);
        if (!fullName.starts_with(nameSpace)) continue;
        const std::string relative = fullName.substr(nameSpace.size());
        if (relative.empty()) return false;

        // Rebuild a coherent prefix table from complete relative paths, retaining
        // AutoCloud root tokens such as %WinMyDocuments% and all subdirectories.
        const size_t slash = relative.find_last_of('/');
        const std::string prefix = slash == std::string::npos ? "" : relative.substr(0, slash + 1);
        const std::string leaf = slash == std::string::npos ? relative : relative.substr(slash + 1);
        auto found = std::find(prefixes.begin(), prefixes.end(), prefix);
        const size_t newIndex = static_cast<size_t>(found - prefixes.begin());
        if (found == prefixes.end()) prefixes.push_back(prefix);

        std::vector<uint8_t> rewritten;
        for (const auto& item : file) {
            if (item.number == 1) WriteString(rewritten, 1, leaf);
            else if (item.number == 7) WriteVarint(rewritten, 7, newIndex);
            else Append(rewritten, item.raw);
        }
        if (!index) WriteVarint(rewritten, 7, newIndex);
        WriteBytes(out, 2, rewritten);
    }
    for (const auto& prefix : prefixes) WriteString(out, 4, prefix);
    return true;
}

} // namespace

RequestRewrite RewriteRequest(std::string_view method, Bytes body) {
    RequestRewrite result;
    const auto* spec = FindMethod(method);
    if (!spec) return result;

    std::vector<Field> fields;
    if (!Parse(body, fields) || !HasWire(fields, spec->appField, 0)) {
        result.status = RewriteStatus::Invalid;
        return result;
    }
    const auto* app = Last(fields, spec->appField);
    if (!app || app->integer == 0) return result;
    if (app->integer > std::numeric_limits<uint32_t>::max()) {
        result.status = RewriteStatus::Invalid;
        return result;
    }
    result.originalAppId = static_cast<uint32_t>(app->integer);
    if (result.originalAppId == kAppId) return result;
    if (spec->sharingField) {
        if (!HasWire(fields, spec->sharingField, 0)) {
            result.status = RewriteStatus::Invalid;
            return result;
        }
        const auto* shared = Last(fields, spec->sharingField);
        // Public/shared files belong to Steam's native UGC flow. Commit requests
        // omit this flag, so the runtime must retain each private begin's ownership.
        if (shared && shared->integer != 0) {
            result.sharedUpload = true;
            return result;
        }
    }
    if (spec->name == "Cloud.EnumerateUserFiles") {
        result.status = RewriteStatus::Invalid;
        return result;
    }
    if ((spec->filenameField &&
         (!HasWire(fields, spec->filenameField, 2) || !Last(fields, spec->filenameField))) ||
        (spec->batch && (!HasWire(fields, 3, 2) || !HasWire(fields, 4, 2)))) {
        result.status = RewriteStatus::Invalid;
        return result;
    }

    const std::string nameSpace = Namespace(result.originalAppId);
    // The original game's synced change number belongs to its previous cloud
    // namespace and must not be used as a cursor into App 760. Always ask for
    // the full inventory; a stale/nonzero cursor could yield a partial delta.
    const bool changelist = spec->name == "Cloud.GetAppFileChangelist";
    if (changelist && !HasWire(fields, 2, 0)) {
        result.status = RewriteStatus::Invalid;
        return result;
    }
    std::vector<uint8_t> rewritten;
    for (const auto& field : fields) {
        if (field.number == spec->appField) {
            WriteVarint(rewritten, field.number, kAppId);
        } else if (changelist && field.number == 2) {
            WriteVarint(rewritten, field.number, 0);
        } else if (field.number == spec->filenameField ||
                   (spec->batch && (field.number == 3 || field.number == 4))) {
            if (field.value.empty()) {
                result.status = RewriteStatus::Invalid;
                return result;
            }
            WriteString(rewritten, field.number, nameSpace + std::string(String(field.value)));
        } else {
            Append(rewritten, field.raw);
        }
    }
    result.body = std::move(rewritten);
    result.status = RewriteStatus::Rewritten;
    return result;
}

bool RewriteResponse(std::string_view method, uint32_t originalAppId, Bytes body,
                     std::vector<uint8_t>& out) {
    std::vector<Field> fields;
    if (!Parse(body, fields)) return false;
    std::vector<uint8_t> rewritten;
    method = BaseMethod(method);
    bool success = true;
    if (method == "Cloud.GetAppFileChangelist")
        success = RewriteChangelist(originalAppId, fields, rewritten);
    else if (method == "Cloud.ClientFileDownload")
        success = ReplaceInteger(fields, 1, originalAppId, rewritten);
    else
        Append(rewritten, body);
    if (!success) return false;
    out = std::move(rewritten);
    return true;
}

bool RewriteRoutingHeader(Bytes header, uint32_t appId, std::vector<uint8_t>& out) {
    std::vector<Field> fields;
    std::vector<uint8_t> rewritten;
    if (!Parse(header, fields) || !ReplaceInteger(fields, 3, appId, rewritten)) return false;
    out = std::move(rewritten);
    return true;
}

} // namespace Steam760
