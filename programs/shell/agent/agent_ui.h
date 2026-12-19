#pragma once
#include <memory>
#include <optional>
#include <string>
#include <vector>

struct UiAction {
    enum Kind { Key, Tap, Swipe, Wait, Screenshot, Sample } kind;
    int x = -1, y = -1, toX = -1, toY = -1, color = -1;
    unsigned key = 0, modifiers = 0, ms = 0;
    bool operator==(const UiAction &) const = default;
    bool sameInput(const UiAction &other) const;
};

struct UiPlan {
    static constexpr unsigned maxActions = 16;
    bool interactive = false;
    std::vector<UiAction> actions;
    bool operator==(const UiPlan &) const = default;
};

// One execution. Only the plan survives an edit. Frame buffers belong to
// Shell and are released as soon as the model message has been encoded.
struct ui_test {
    explicit ui_test(const UiPlan &plan) : plan(plan) { }
    std::string images() const;
    std::string observations() const;
    std::string coverage(std::string &review) const;

    const UiPlan &plan;
    unsigned index = 0, phase = 0, sent = 0, due = 0, width = 0, height = 0;
    bool failed = false, pendingTap = false;
    struct Frame {
        std::unique_ptr<unsigned char[]> rgb;
        unsigned number;
    } frames[3];
    unsigned count = 0;
    std::optional<int> samples[UiPlan::maxActions]; // observed pixels by action index
    char partial[256]{};
    void capture(struct build_log *, const UiAction *action);
};
