#define NANOSVG_IMPLEMENTATION
#include <cstdio>
#include <cstring>
#include <cmath>
#include "nanosvg/nanosvg.h"
// The core's encrypted log files ask a web address for a key. The engine writes no such logs and has no network.
#include "slic3r/Utils/Http.hpp"
#include "slic3r/Utils/BBLUtil.hpp"
#include <stdexcept>
namespace Slic3r {
struct Http::priv {};
Http::Http(const std::string &) {} Http::Http(Http &&o) : p(std::move(o.p)) {} Http::~Http() {}
Http Http::get(std::string) { throw std::runtime_error("the engine has no network"); }
Http &Http::timeout_max(long) { return *this; } Http &Http::on_complete(CompleteFn) { return *this; } Http &Http::on_error(ErrorFn) { return *this; } void Http::perform_sync() {}
bool BBL_Encrypt::AES256CBC_Encrypt(unsigned char *, unsigned, unsigned char *, unsigned &, const std::string &, const std::string &) { return false; }
bool BBL_Encrypt::AES256CBC_Decrypt(unsigned char *, unsigned, unsigned char *, unsigned &, const std::string &, const std::string &) { return false; }
}
