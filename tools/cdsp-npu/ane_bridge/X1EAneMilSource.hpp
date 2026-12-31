/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <CommonCrypto/CommonDigest.h>
#include <sys/time.h>
#include <map>
#include <set>

namespace x1e_ane {

// A generation is immutable. Handles (including queued requests) pin the
// generation, even when another compile has replaced the same cache ID.
struct MilSource {
    std::string path;
    std::string digest;
    std::string graph_path;
};

class MilSourceStore {
    static constexpr uint64_t limit = 2ULL << 30;
    NSString *root;
    std::map<std::string, std::weak_ptr<MilSource>> pins;
    using Files = std::set<std::string>;

    static bool manifest(NSString *file, Files &files) {
        NSString *text = [NSString stringWithContentsOfFile:file encoding:NSUTF8StringEncoding error:nil];
        if (!text.length) return false;
        files.emplace(file.lastPathComponent.UTF8String);
        NSRegularExpression *pattern = [NSRegularExpression regularExpressionWithPattern:
            @"BLOBFILE\\s*\\(\\s*(?:path\\s*=\\s*)?(?:string|tensor<string,\\s*\\[\\]>)\\s*\\(\\s*\"([^\"]+)\"" options:0 error:nil];
        auto range = NSMakeRange(0, text.length);
        auto matches = [pattern matchesInString:text options:0 range:range];
        if (matches.count != [text componentsSeparatedByString:@"BLOBFILE"].count - 1) return false;
        for (NSTextCheckingResult *match in matches) {
            NSString *rel = [text substringWithRange:[match rangeAtIndex:1]];
            if ([rel hasPrefix:@"@model_path/"]) rel = [rel substringFromIndex:12];
            if (![rel hasSuffix:@".bin"] || rel.isAbsolutePath || ![rel.stringByStandardizingPath isEqual:rel] ||
                [rel.pathComponents containsObject:@".."] || [rel hasPrefix:@"~"]) return false;
            files.emplace(rel.UTF8String);
        }
        return true;
    }

    static std::string fingerprint(NSString *dir, const Files &files, uint64_t &bytes) {
        CC_SHA256_CTX hash;
        CC_SHA256_Init(&hash);
        bytes = 0;
        for (auto &rel : files) {
            NSString *file = [dir stringByAppendingPathComponent:@(rel.c_str())];
            struct stat st{};
            if (lstat(file.fileSystemRepresentation, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
                uint64_t(st.st_size) > limit - bytes ||
                ![file.stringByResolvingSymlinksInPath isEqual:[dir.stringByResolvingSymlinksInPath
                                                               stringByAppendingPathComponent:@(rel.c_str())]]) return {};
            @autoreleasepool {
                NSData *data = [NSData dataWithContentsOfFile:file options:NSDataReadingMappedIfSafe error:nil];
                if (data.length != size_t(st.st_size)) return {};
                CC_SHA256_Update(&hash, rel.c_str(), CC_LONG(rel.size() + 1));
                CC_SHA256_Update(&hash, &st.st_size, sizeof(st.st_size));
                CC_SHA256_Update(&hash, data.bytes, CC_LONG(data.length));
                bytes += data.length;
            }
        }
        unsigned char digest[CC_SHA256_DIGEST_LENGTH];
        CC_SHA256_Final(digest, &hash);
        char hex[sizeof(digest) * 2 + 1];
        for (size_t i = 0; i < sizeof(digest); i++) snprintf(hex + 2 * i, 3, "%02x", digest[i]);
        return hex;
    }

    bool make_room(uint64_t needed) {
        NSFileManager *fm = NSFileManager.defaultManager;
        NSArray *entries = [fm contentsOfDirectoryAtPath:root error:nil];
        if (!entries) return false;
        uint64_t total = needed;
        struct Entry { time_t age; std::string name; uint64_t size; };
        std::vector<Entry> victims;
        for (NSString *name in entries) {
            NSString *dir = [root stringByAppendingPathComponent:name];
            struct stat st{};
            if (lstat(dir.fileSystemRepresentation, &st) || !S_ISDIR(st.st_mode)) return false;
            const auto modified = st.st_mtime;
            uint64_t size = 0;
            NSArray *items = [fm subpathsOfDirectoryAtPath:dir error:nil];
            if (!items) return false;
            for (NSString *rel in items) {
                if (lstat([dir stringByAppendingPathComponent:rel].fileSystemRepresentation, &st)) return false;
                if (S_ISREG(st.st_mode)) size += st.st_size;
            }
            total += size;
            auto pin = pins.find(name.UTF8String);
            if (pin != pins.end() && !pin->second.expired()) continue;
            if (pin != pins.end()) pins.erase(pin);
            victims.push_back({modified, name.UTF8String, size});
        }
        std::sort(victims.begin(), victims.end(), [](auto &a, auto &b) { return a.age < b.age; });
        for (auto &v : victims) {
            if (total <= limit) break;
            if ([fm removeItemAtPath:[root stringByAppendingPathComponent:@(v.name.c_str())] error:nil]) total -= v.size;
        }
        return total <= limit;
    }

public:
    explicit MilSourceStore(const char *base) : root([@(base) stringByAppendingPathComponent:@"mil-sources-v1"]) {}

    // Only called under the daemon's build mutex. A failed copy never publishes
    // a new cid record or changes the previous generation.
    std::shared_ptr<MilSource> persist(NSString *file, NSData *translated = nil) {
        Files files;
        if (!manifest(file, files)) return {};
        NSString *dir = file.stringByDeletingLastPathComponent;
        uint64_t size = 0;
        std::string id = fingerprint(dir, files, size);
        if (id.empty() || translated.length > limit - size) return {};
        NSString *adapter = @"bgra-v1.mil";
        if (translated) {
            if ([file.lastPathComponent isEqual:adapter]) return {};
            id += "-bgra-v1";
        }
        NSString *dst = [root stringByAppendingPathComponent:@(id.c_str())];
        NSFileManager *fm = NSFileManager.defaultManager;
        if (![fm createDirectoryAtPath:root withIntermediateDirectories:YES
                             attributes:@{NSFilePosixPermissions:@0700} error:nil]) return {};
        if (![fm fileExistsAtPath:dst]) {
            if ([dir.stringByDeletingLastPathComponent isEqual:root] || !make_room(size + translated.length)) return {};
            NSString *tmp = [root stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
            bool copied = true;
            for (auto &rel : files) {
                NSString *out = [tmp stringByAppendingPathComponent:@(rel.c_str())];
                if (![fm createDirectoryAtPath:out.stringByDeletingLastPathComponent withIntermediateDirectories:YES
                                     attributes:nil error:nil] ||
                    ![fm copyItemAtPath:[dir stringByAppendingPathComponent:@(rel.c_str())] toPath:out error:nil]) {
                    copied = false;
                    break;
                }
            }
            if (translated && ![translated writeToFile:[tmp stringByAppendingPathComponent:adapter] atomically:NO]) copied = false;
            if (!copied || fingerprint(tmp, files, size) != id.substr(0, 64) || ![fm moveItemAtPath:tmp toPath:dst error:nil]) {
                [fm removeItemAtPath:tmp error:nil];
                return {};
            }
        } else if (![dir isEqual:dst] && fingerprint(dst, files, size) != id.substr(0, 64)) {
            return {};
        }
        NSString *adapted = [dst stringByAppendingPathComponent:adapter];
        if (translated && ![translated isEqualToData:[NSData dataWithContentsOfFile:adapted]]) return {};
        utimes(dst.fileSystemRepresentation, nullptr);
        auto &pin = pins[id];
        if (auto old = pin.lock()) return old;
        auto source = std::make_shared<MilSource>();
        source->path = [dst stringByAppendingPathComponent:file.lastPathComponent].UTF8String;
        source->graph_path = translated ? adapted.UTF8String : source->path;
        source->digest = id;
        pin = source;
        return source;
    }
};

} // namespace x1e_ane
