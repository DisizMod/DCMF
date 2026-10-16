#pragma once

#define NOMINMAX

#pragma warning(push)
#include <RE/Skyrim.h>
#include <REL/Relocation.h>
#include <SKSE/SKSE.h>
#pragma warning(pop)

#include <format>
#include <memory>
#include <string>
#include <string_view>

using namespace std::literals;

namespace logger = SKSE::log;
