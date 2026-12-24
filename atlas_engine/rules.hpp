#pragma once
#include <nlohmann/json.hpp>
#include <vector>
namespace Slic3r { class DynamicPrintConfig; }
nlohmann::json rules_run(Slic3r::DynamicPrintConfig &c, const std::vector<bool> &answers);
nlohmann::json rules_screen(const Slic3r::DynamicPrintConfig &c);
