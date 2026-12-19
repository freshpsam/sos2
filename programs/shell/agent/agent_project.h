#pragma once
#include "agent_ui.h"
#include <map>
#include <optional>
#include <string>

// One Shell-selected project. The model supplies only names relative to src.
class AgentProject {
public:
    explicit AgentProject(const char *id) : id(id), root("/apps/" + this->id + "/src") { }
    bool open();
    std::string list(const std::string &folder);
    std::string read(const std::string &name);
    std::string write(const std::string &name, const std::string &text, const char *replace);
    void beginTask() { input.clear(); plan = {}; screens.clear(); trials.clear(); review.clear(); }
    std::string build(const char *stdinText = nullptr, UiPlan test = {});
    bool vision = true;
    std::string screens; // latest test only, sent once outside text history
    std::string review; // measured difference to check before accepting an answer
    void rollback();
    bool dirty() const { return changed; }
    unsigned failures = 0;
    size_t tests() const { return trials.size(); }
    bool repeated() const { return !trials.empty() && trials.back().repeat; }

private:
    struct Trial {
        size_t source;
        std::string input;
        UiPlan plan;
        std::string observations;
        bool ok, repeat;
    };
    std::vector<Trial> trials;
    std::string feedback(const ui_test &ui, bool ok, const struct build_log &log);
    bool allowed(const std::string &name) const;
    const std::string id, root;
    std::string input; // replay the same input on repairs within this request
    UiPlan plan;
    bool changed = false;
    // Remember what the model saw. Restore only our own unverified edits if
    // the session is interrupted, never a concurrent edit from another Shell.
    std::map<std::string, std::string> seen;
    std::map<std::string, std::optional<std::string>> originals;
};
