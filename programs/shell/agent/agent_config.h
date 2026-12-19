#pragma once
#include "http_client.h"

struct AgentConfig {
    std::string base, model;
    SOS2::HTTP::Request request;

    // Read and validate the Shell file for this session. Null on success.
    const char *load();
};
