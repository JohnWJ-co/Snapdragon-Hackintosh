// SPDX-License-Identifier: MIT
// Host ASan+UBSan static & unit verifier for X1E writable sysctl permissions.
//
// Enforces that writable (CTLFLAG_RW / CTLFLAG_WR) sysctls across patches/xnu-x1e
// and tools/stage1-kc do NOT grant unprivileged write access via CTLFLAG_ANYBODY,
// except for explicitly allowlisted recovery / legacy-viewer interfaces:
//   - debug.x1e_boot_wdog: emergency watchdog disarm (non-root login/SSH recovery)
//   - debug.x1e_camera_stream / debug.x1e_camera_live: legacy non-root viewer path
//
// Read-only (CTLFLAG_RD) telemetry sysctls are unaffected.

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

struct Violation {
    std::string file;
    size_t line = 0u;
    std::string name;
};

struct AuditResult {
    size_t filesScanned = 0u;
    size_t totalWritableAnybody = 0u;
    std::set<std::string> foundAllowlisted;
    std::vector<Violation> unauthorized;
};

const std::set<std::string> kAllowedWritableAnybody = {
    "x1e_boot_wdog",
    "x1e_camera_stream",
    "x1e_camera_live",
};

bool hasTargetExtension(const fs::path &p)
{
    const std::string ext = p.extension().string();
    return ext == ".c" || ext == ".cc" || ext == ".cpp" || ext == ".h" ||
           ext == ".hpp" || ext == ".m" || ext == ".mm" || ext == ".patch";
}

std::string trim(const std::string &s)
{
    size_t a = 0u;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n'))
        ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1u] == ' ' || s[b - 1u] == '\t' || s[b - 1u] == '\r' || s[b - 1u] == '\n'))
        --b;
    return s.substr(a, b - a);
}

// Extract the 3rd macro argument (sysctl node name) from SYSCTL_PROC / SYSCTL_OID_MANUAL / SYSCTL_INT.
std::string extractSysctlName(const std::string &macroText)
{
    const size_t open = macroText.find('(');
    if (open == std::string::npos)
        return {};
    size_t pos = open + 1u;
    int argIdx = 0;
    while (pos < macroText.size()) {
        size_t comma = macroText.find(',', pos);
        if (comma == std::string::npos)
            break;
        if (argIdx == 2)
            return trim(macroText.substr(pos, comma - pos));
        pos = comma + 1u;
        ++argIdx;
    }
    return {};
}

void auditText(const std::string &label, const std::string &content, bool isPatch, AuditResult &out)
{
    std::istringstream iss(content);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(iss, line))
        lines.push_back(line);

    for (size_t i = 0u; i < lines.size(); ++i) {
        const std::string &cur = lines[i];
        if (isPatch) {
            if (cur.empty() || cur[0] != '+')
                continue;
            if (cur.size() >= 3u && cur.compare(0u, 3u, "+++") == 0)
                continue;
        }
        if (cur.find("CTLFLAG_ANYBODY") == std::string::npos)
            continue;
        const bool isWritable = (cur.find("CTLFLAG_RW") != std::string::npos) ||
                                (cur.find("CTLFLAG_WR") != std::string::npos);
        if (!isWritable)
            continue;

        // Reconstruct up to 2 preceding lines to locate the SYSCTL_* macro header.
        std::string window = cur;
        if (cur.find("SYSCTL_") == std::string::npos) {
            for (size_t back = 1u; back <= 2u && i >= back; ++back) {
                const std::string &prev = lines[i - back];
                window = prev + " " + window;
                if (prev.find("SYSCTL_") != std::string::npos)
                    break;
            }
        }
        if (window.find("SYSCTL_") == std::string::npos)
            continue;

        const std::string name = extractSysctlName(window);
        out.totalWritableAnybody++;
        if (kAllowedWritableAnybody.count(name) != 0u) {
            out.foundAllowlisted.insert(name);
        } else {
            out.unauthorized.push_back(Violation{ label, i + 1u, name.empty() ? "<unknown>" : name });
        }
    }
}

AuditResult auditRepository(const fs::path &root)
{
    AuditResult res{};
    const std::vector<fs::path> dirs = {
        root / "patches" / "xnu-x1e",
        root / "tools" / "stage1-kc",
    };
    for (const fs::path &dir : dirs) {
        if (!fs::exists(dir))
            continue;
        for (const auto &entry : fs::recursive_directory_iterator(dir)) {
            if (!entry.is_regular_file())
                continue;
            const fs::path &p = entry.path();
            if (!hasTargetExtension(p))
                continue;
            // Skip test files themselves.
            if (p.filename().string().rfind("test_", 0u) == 0u)
                continue;
            std::ifstream ifs(p);
            if (!ifs)
                continue;
            std::ostringstream oss;
            oss << ifs.rdbuf();
            res.filesScanned++;
            auditText(fs::relative(p, root).string(), oss.str(), p.extension() == ".patch", res);
        }
    }
    return res;
}

void testSyntheticParserChecks()
{
    // 1. Unauthorized RW+ANYBODY must be caught.
    {
        AuditResult r{};
        const std::string bad =
            "SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_sleep_enable,\n"
            "                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,\n"
            "                  nullptr, 0, fn, \"I\", \"bad\");\n";
        auditText("synthetic.cpp", bad, false, r);
        assert(r.unauthorized.size() == 1u);
        assert(r.unauthorized[0].name == "x1e_sleep_enable");
    }
    // 2. Patch added line caught; removed '-' line ignored.
    {
        AuditResult r{};
        const std::string patch =
            "-SYSCTL_PROC(_debug, OID_AUTO, x1e_old_bad,\n"
            "-    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,\n"
            "+SYSCTL_PROC(_debug, OID_AUTO, x1e_new_bad,\n"
            "+    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,\n";
        auditText("synthetic.patch", patch, true, r);
        assert(r.unauthorized.size() == 1u);
        assert(r.unauthorized[0].name == "x1e_new_bad");
    }
    // 3. Read-only CTLFLAG_RD | CTLFLAG_ANYBODY is permitted.
    {
        AuditResult r{};
        const std::string ro =
            "SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_tsens,\n"
            "                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,\n"
            "                  nullptr, 0, fn, \"A\", \"ro\");\n";
        auditText("synthetic_ro.cpp", ro, false, r);
        assert(r.unauthorized.empty());
        assert(r.totalWritableAnybody == 0u);
    }
    // 4. Emergency recovery exemption debug.x1e_boot_wdog is explicitly allowlisted.
    {
        AuditResult r{};
        const std::string ok =
            "SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_boot_wdog, "
            "CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,\n";
        auditText("synthetic_wdog.cpp", ok, false, r);
        assert(r.unauthorized.empty());
        assert(r.foundAllowlisted.count("x1e_boot_wdog") == 1u);
    }
}

} // namespace

int main(int argc, char **argv)
{
    testSyntheticParserChecks();

    const fs::path root = (argc >= 2) ? fs::path(argv[1]) : fs::current_path();
    const AuditResult res = auditRepository(root);
    assert(res.filesScanned > 0u);

    if (res.foundAllowlisted.count("x1e_boot_wdog") != 1u) {
        std::fprintf(stderr, "FAIL: emergency recovery exemption debug.x1e_boot_wdog missing CTLFLAG_ANYBODY!\n");
        return 1;
    }

    if (!res.unauthorized.empty()) {
        std::fprintf(stderr, "FAIL: %zu unauthorized writable CTLFLAG_ANYBODY sysctl(s) found:\n",
                     res.unauthorized.size());
        for (const auto &v : res.unauthorized)
            std::fprintf(stderr, "  %s:%zu: %s\n", v.file.c_str(), v.line, v.name.c_str());
        return 1;
    }

    std::printf("PASS test_sysctl_permissions: scanned %zu files, 0 unauthorized RW+ANYBODY (%zu allowlisted: x1e_boot_wdog preserved)\n",
                res.filesScanned, res.foundAllowlisted.size());
    return 0;
}
