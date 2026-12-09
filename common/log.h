#pragma once
#include <string>
#include <mutex>
#include <iostream>
#include "util.h"

namespace rc {
// rc-agent logs to stdout (its console is the user-visible activity log);
// rc-mcp logs to stderr because stdout carries the MCP protocol.
inline std::ostream*& LogStream() { static std::ostream* s = &std::cout; return s; }
inline std::mutex& LogMutex() { static std::mutex m; return m; }
inline void Log(const std::string& msg) {
    std::lock_guard<std::mutex> lk(LogMutex());
    *LogStream() << "[" << LocalTime("%H:%M:%S") << "] " << msg << std::endl;
}
} // namespace rc
