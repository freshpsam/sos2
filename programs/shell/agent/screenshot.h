#pragma once
#include <memory>
#include <string>

// The full-resolution frame lives only until the build result is encoded.
struct agent_screenshot {
    unsigned width = 0, height = 0;
    std::unique_ptr<unsigned char[]> rgb;
    std::string message() const;
};
