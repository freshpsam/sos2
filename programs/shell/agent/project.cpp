#include "project.h"
#include "screenshot.h"
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sos2/terminal.h>
extern "C" {
#include "shell/app.h"
#include "shell/shell.h"
}

using std::string;

bool AgentProject::open() {
    struct stat st;
    if (stat(("/apps/" + id).c_str(), &st) && errno == ENOENT) return create_app(id.c_str());
    if (!stat(root.c_str(), &st) && S_ISDIR(st.st_mode)) return true;
    term_print("Cannot open project source directory\n");
    return false;
}

// No links on SOS2. Require canonical relative paths, including for files
// that do not exist yet. A hidden component could be a staged Shell write.
bool AgentProject::allowed(const string &name) const {
    if (root.size() + 1 + name.size() > USER_PATH_MAX) return false;
    bool first = true;
    for (unsigned char ch : name) {
        if (first && (ch == '/' || ch == '.')) return false;
        if (ch < ' ' || ch > '~' || ch == '\\') return false;
        first = ch == '/';
    }
    return !first;
}

string AgentProject::list(const string &folder) {
    if (!folder.empty() && !allowed(folder))
        return "Invalid directory. Use an empty string for src.";
    string path = folder.empty() ? root : root + "/" + folder;
    DIR *dir = opendir(path.c_str());
    if (!dir) return "Cannot open directory";
    string names;
    while (auto *entry = readdir(dir)) {
        if (entry->d_name[0] == '.') continue;
        names += entry->d_name;
        if (entry->d_type == DT_DIR) names += '/';
        names += '\n';
        if (names.size() > 8192) {
            names += "(listing truncated)\n";
            break;
        }
    }
    closedir(dir);
    return names.empty() ? "Empty directory" : names;
}

static constexpr size_t maxFile = 32768; // also Shell's editor limit

// A missing file and an empty one have different rollback and overwrite rules.
static bool load(const string &path, std::optional<string> &text) {
    struct stat st;
    if (stat(path.c_str(), &st)) return errno == ENOENT;
    if (!S_ISREG(st.st_mode) || st.st_size < 0 || (size_t)st.st_size > maxFile) return false;
    FILE *file = fopen(path.c_str(), "r");
    if (!file) return false;
    string bytes(st.st_size, '\0');
    bool ok = fread(bytes.data(), 1, bytes.size(), file) == bytes.size() &&
              fgetc(file) == EOF && !ferror(file);
    fclose(file);
    // A request holds UTF-8 only. A repaired copy would lose bytes when the
    // model writes the file back.
    if (!ok || bytes.find('\0') != string::npos || !repair_utf8(bytes.data(), bytes.size()))
        return false;
    text = std::move(bytes);
    return true;
}

string AgentProject::read(const string &name) {
    if (!allowed(name)) return "Invalid source path";
    std::optional<string> text;
    string path = root + "/" + name;
    if (!load(path, text)) return "Cannot read. Only UTF-8 text files up to 32768 bytes.";
    if (originals.contains(path) && seen.at(path) != text)
        return "Concurrent edit. Stop editing this file.";
    if (!text) {
        // A fresh read acknowledges an external deletion. A later write
        // may create the file, but must not overwrite a new external copy.
        seen.erase(path);
        return "File not found";
    }
    seen[path] = *text;
    return *text;
}

string AgentProject::write(const string &name, const string &text, const char *replace) {
    if (!allowed(name)) return "Invalid source path";
    string path = root + "/" + name;
    std::optional<string> before;
    if (!load(path, before)) return "Cannot open. Only UTF-8 text files up to 32768 bytes.";
    auto last = seen.find(path);
    if (last != seen.end() && before != last->second)
        return "File changed externally. Read it again before editing.";
    string after;
    if (replace) {
        if (!before || !*replace) return "Need an existing file and nonempty old_text";
        auto at = before->find(replace);
        if (at == string::npos || before->find(replace, at + 1) != string::npos)
            return "old_text must match exactly once. Read the file and retry.";
        after = *before;
        after.replace(at, strlen(replace), text);
    } else {
        if (before && last == seen.end()) return "Read the existing file before replacing it.";
        after = text;
    }
    if (after.size() > maxFile) return "File exceeds 32768 bytes. Split it into modules.";
    if (before == after) return "Unchanged";
    // Allocate the tracking entry before replacing the file.
    auto [saved, first] = seen.try_emplace(path);
    auto [original, inserted] = originals.try_emplace(path, before);
    if (!save_text(path.c_str(), after.data(), after.size())) {
        if (inserted) originals.erase(original);
        if (first) seen.erase(saved);
        if (name.starts_with("src/")) return "Already in src. Retry with path " + name.substr(4);
        return "Cannot save source file. Check the folder and free space.";
    }
    saved->second = std::move(after);
    changed = true;
    term_print(("Saved " + name + "\n").c_str());
    return "Saved " + name;
}

// A rewrite can move a compiler error without addressing it. Keep the file
// and diagnostic in the comparison, but ignore :line: in compiler locations.
static string compilerMessages(string text) {
    for (size_t at = 0; (at = text.find(':', at)) != string::npos;) {
        size_t first = ++at;
        while (at < text.size() && text[at] >= '0' && text[at] <= '9') ++at;
        if (at > first && at < text.size() && text[at] == ':') {
            text.erase(first, at - first);
            at = first;
        }
    }
    return text;
}

// A version that failed one scenario can be useful for another, and a
// visual match can be intentional (e.g. a refactor).
string AgentProject::feedback(bool ok, const build_log &log) {
    std::hash<std::string_view> hash;
    size_t source = 0;
    for (const auto &[path, content] : seen) {
        source = source * 31 + hash(path);
        source = source * 31 + hash(content);
    }
    // Compare the final pixels and app output independently of frame timing.
    const auto &screen = *log.screen;
    Trial current{source, input, 0, std::nullopt, ok, false};
    if (screen.rgb) {
        current.frame = hash({(const char *)screen.rgb.get(), screen.width * screen.height * 3});
        if (auto *output = strstr(log.text, "Output:\n")) current.diagnostics = hash(output);
    } else if (log.tested) current.diagnostics = hash(log.text);
    else current.diagnostics = hash(compilerMessages(log.text));
    size_t matching = 0, previous = 0;
    for (size_t i = 0; i < trials.size(); ++i) {
        const auto &past = trials[i];
        if (past.input != input || past.ok != ok || past.frame != current.frame ||
            past.diagnostics != current.diagnostics) continue;
        matching = i + 1;
        if (past.source == source) previous = i + 1;
    }

    string note;
    if (previous) {
        current.repeat = true;
        note = "Repeated source, test and " + string(current.frame ? "screenshot" : "diagnostics") +
               " from attempt " + std::to_string(previous) + ". ";
    } else if (matching && (current.frame || !ok)) {
        note = string(current.frame ? "Same screenshot" : "Same failure") +
               " as attempt " + std::to_string(matching) + " despite different source. ";
    }
    if (!note.empty())
        note += "Avoid cycling through edits. If unresolved, test a different hypothesis or "
                "inspect the API.\n";
    trials.push_back(std::move(current));
    return note;
}

string AgentProject::build(const char *stdinText) {
    if (stdinText) {
        if (strlen(stdinText) > USER_RUN_INPUT_MAX) return "Use at most 1024 bytes of stdin.";
        input = stdinText;
    }
    term_print(
        ("Building " + id + " (attempt " + std::to_string(trials.size() + 1) + ")...\n").c_str());
    agent_screenshot screen;
    build_log log{};
    log.confined = true;
    log.screen = &screen;
    bool ok = build_app(id.c_str(), TEST_AND_INSTALL, input.c_str(), &log);
    changed = false;
    if (ok) {
        originals.clear();
        failures = 0;
    } else ++failures;
    string note = feedback(ok, log);
    term_color(ok ? TERM_COLOR_LIGHT_GREEN : TERM_COLOR_LIGHT_RED, TERM_COLOR_BLACK);
    term_print(log.text);
    term_color(TERM_COLOR_LIGHT_GREY, TERM_COLOR_BLACK);
    term_print(note.c_str());
    screenshot = vision ? screen.message() : "";
    if (screen.rgb && screenshot.empty())
        build_print(&log, "Screenshot unavailable. Use source and diagnostics.\n");
    string result = "Attempt " + std::to_string(trials.size()) + "\n";
    if (!ok) result += log.tested ? "Runtime test or install failed. Diagnose and retry.\n" :
                                   "Build failed. Fix the errors and rebuild.\n";
    return result + log.text + note;
}

void AgentProject::rollback() {
    if (!originals.empty()) term_print("Restoring sources since the last successful test...\n");
    for (const auto &[path, before] : originals) {
        std::optional<string> current;
        if (!load(path, current) || current != seen.at(path) ||
            (before ? !save_text(path.c_str(), before->data(), before->size())
                    : unlink(path.c_str())))
            term_print(("Could not restore " + path + ". Check it before continuing.\n").c_str());
    }
    originals.clear();
    seen.clear();
    changed = false;
    failures = 0;
}
