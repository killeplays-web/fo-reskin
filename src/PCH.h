#pragma once

#include <F4SE/F4SE.h>
#include <RE/Fallout.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>
#include <spdlog/sinks/basic_file_sink.h>

#ifndef DLLEXPORT
#define DLLEXPORT __declspec(dllexport)
#endif

namespace logger = F4SE::log;
using namespace std::literals;
