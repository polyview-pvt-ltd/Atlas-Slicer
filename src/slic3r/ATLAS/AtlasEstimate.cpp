#include "AtlasEstimate.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <miniz.h>

#include "libslic3r/miniz_extension.hpp"

namespace Slic3r { namespace Atlas {

static bool starts(const std::string &s, const char *with) { return s.compare(0, std::strlen(with), with) == 0; }

// The number after a letter in a G-code line ("E" in "G1 X1 E.05"); comments are left out by the caller.
static bool word(const std::string &s, char letter, double &v)
{
    for (size_t i = s.find(' '); i != std::string::npos; i = s.find(' ', i + 1))
        if (i + 1 < s.size() && s[i + 1] == letter) {
            const char *from = s.c_str() + i + 2;
            char       *end;
            v = std::strtod(from, &end);
            return end != from;
        }
    return false;
}

// "; filament_vendor = "Bambu Lab";eSUN" -> its parts
static std::vector<std::string> parts(const std::string &line)
{
    std::vector<std::string> out(1);
    bool                     quoted = false;
    for (size_t i = line.find('=') + 1; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '"') quoted = !quoted;
        else if (c == ';' && !quoted) out.emplace_back();
        else if (c != ' ' || !out.back().empty()) out.back() += c;
    }
    return out;
}

void read_gcode(Estimate &e, const std::function<void(const std::function<void(const std::string &)> &)> &lines, size_t most_points)
{
    const size_t                     n = e.filaments.size();
    std::vector<double>              now(n, 0.), top(n, 0.); // mm of filament pushed out, and the most so far
    std::vector<std::vector<double>> by_layer;               // by_layer[k]: up to the end of layer k
    std::vector<long>                secs;
    std::vector<std::string>         vendor, preset;
    int                              cur = -1, layer = 0;
    double                           last_e = 0;
    bool                             relative = true;
    long                             left = e.secs;

    auto end_of_layer = [&](int k) { // layers k and before are done
        while ((int) by_layer.size() <= k) { by_layer.push_back(top); secs.push_back(std::max(secs.empty() ? 0l : secs.back(), e.secs - left)); }
    };
    auto choose = [&](double index) {
        for (size_t i = 0; i < n; ++i)
            if (e.filaments[i].index == (int) index) cur = (int) i;
    };
    lines([&](const std::string &raw) {
        if (raw.empty()) return;
        if (raw[0] == ';') {
            if (starts(raw, "; total layer number:")) e.layers = std::atoi(raw.c_str() + 21);
            else if (starts(raw, "; filament_vendor =")) vendor = parts(raw);
            else if (starts(raw, "; filament_settings_id =")) preset = parts(raw);
            return;
        }
        const std::string s = raw.substr(0, raw.find(';'));
        double            v;
        if (s[0] == 'G') {
            const int g = std::atoi(s.c_str() + 1);
            if (g == 92) { if (word(s, 'E', v)) last_e = v; return; }
            if (g > 3 || !word(s, 'E', v)) return;
            const double push = relative ? v : v - last_e;
            if (!relative) last_e = v;
            if (cur < 0 && n == 1) cur = 0;
            if (cur < 0) return;
            now[cur] += push; // pulling back and pushing again cancel each other out
            top[cur] = std::max(top[cur], now[cur]);
        } else if (s[0] == 'M') {
            if (starts(s, "M83")) relative = true;
            else if (starts(s, "M82")) relative = false;
            else if (starts(s, "M73 ")) {
                if (word(s, 'R', v) && v >= 0) left = std::min(e.secs, (long) v * 60);
                if (word(s, 'L', v) && v > layer && v < 1e6) { end_of_layer((int) v - 1); layer = (int) v; }
            } else if ((starts(s, "M620 ") || starts(s, "M1020 ")) && word(s, 'S', v)) choose(v);
        } else if (s[0] == 'T' && s.size() > 1 && s[1] >= '0' && s[1] <= '9') choose(std::atof(s.c_str() + 1)); // T255, T1000…: no filament
    });
    for (size_t i = 0; i < n; ++i) {
        const size_t k = e.filaments[i].index;
        if (k < vendor.size()) e.filaments[i].brand = vendor[k];
        if (k < preset.size()) e.filaments[i].preset = preset[k];
    }
    if (layer < 1) return; // no layer marks: totals only
    left = 0;
    end_of_layer(layer);
    if (e.layers < layer) e.layers = layer;

    // The slicer's own grams are the total; the G-code says how they are spread over the layers.
    const size_t count = by_layer.size(), step = std::max<size_t>(1, (count + most_points - 2) / std::max<size_t>(1, most_points - 1));
    for (size_t k = 0; k < count; k = k + 1 == count ? count : std::min(k + step, count - 1)) {
        std::vector<long> row(n);
        for (size_t i = 0; i < n; ++i)
            row[i] = k + 1 == count ? e.filaments[i].mg : top[i] > 0 ? std::min(e.filaments[i].mg, (long) (e.filaments[i].mg * (by_layer[k][i] / top[i]))) : 0;
        e.at.push_back((int) k); e.mg.push_back(row); e.at_secs.push_back(k + 1 == count ? e.secs : secs[k]);
    }
}

static std::string attribute(const std::string &tag, const char *name)
{
    const std::string key = std::string(" ") + name + "=\"";
    const size_t      i = tag.find(key), j = i == std::string::npos ? i : tag.find('"', i + key.size());
    return j == std::string::npos ? std::string() : tag.substr(i + key.size(), j - i - key.size());
}

static bool read_info(const std::string &info, int plate, Estimate &e)
{
    for (size_t i = info.find("<plate>"); i != std::string::npos; i = info.find("<plate>", i + 1)) {
        const std::string part = info.substr(i, info.find("</plate>", i) - i);
        Estimate          f;
        int               index = 0;
        for (size_t t = part.find('<'); t != std::string::npos; t = part.find('<', t + 1)) {
            const std::string tag = part.substr(t, part.find('>', t) - t);
            if (starts(tag, "<metadata ")) {
                const std::string key = attribute(tag, "key"), value = attribute(tag, "value");
                if (key == "index") index = std::atoi(value.c_str());
                else if (key == "prediction") f.secs = std::max(0l, std::atol(value.c_str()));
            } else if (starts(tag, "<filament ")) {
                Filament x;
                x.index    = std::atoi(attribute(tag, "id").c_str()) - 1;
                x.material = attribute(tag, "type"); x.colour = attribute(tag, "color");
                x.mg       = (long) (std::max(0., std::atof(attribute(tag, "used_g").c_str())) * 1000 + 0.5);
                if (x.index >= 0 && f.filaments.size() < 32) f.filaments.push_back(x);
            }
        }
        if (index == plate) { e = f; return true; }
    }
    return false;
}

struct Lines // cuts what comes out of the archive into lines
{
    const std::function<void(const std::string &)> &to;
    std::string                                     rest;
    static size_t write(void *me, mz_uint64, const void *data, size_t size)
    {
        auto       *l = static_cast<Lines *>(me);
        const char *p = static_cast<const char *>(data), *end = p + size;
        while (p < end) {
            const char *nl = static_cast<const char *>(std::memchr(p, '\n', end - p));
            if (l->rest.size() < 65536) l->rest.append(p, (nl ? nl : end) - p); // a longer line is no G-code
            if (!nl) break;
            if (!l->rest.empty() && l->rest.back() == '\r') l->rest.pop_back();
            l->to(l->rest);
            l->rest.clear();
            p = nl + 1;
        }
        return size;
    }
};

bool read_sliced(const std::string &path, int plate, Estimate &e)
{
    mz_zip_archive zip;
    mz_zip_zero_struct(&zip);
    if (!open_zip_reader(&zip, path)) return false;
    bool        ok   = false;
    size_t      size = 0;
    const int   at   = mz_zip_reader_locate_file(&zip, "Metadata/slice_info.config", nullptr, 0);
    mz_zip_archive_file_stat st;
    if (at >= 0 && mz_zip_reader_file_stat(&zip, at, &st) && st.m_uncomp_size < 16 * 1024 * 1024)
        if (void *p = mz_zip_reader_extract_to_heap(&zip, at, &size, 0)) {
            ok = read_info(std::string(static_cast<const char *>(p), size), plate, e);
            mz_free(p);
        }
    if (ok) {
        const std::string name = "Metadata/plate_" + std::to_string(plate) + ".gcode";
        const int         g    = mz_zip_reader_locate_file(&zip, name.c_str(), nullptr, 0);
        if (g >= 0) read_gcode(e, [&](const std::function<void(const std::string &)> &to) {
            Lines l{to, {}};
            mz_zip_reader_extract_to_callback(&zip, g, Lines::write, &l, 0);
            if (!l.rest.empty()) to(l.rest);
        });
    }
    close_zip_reader(&zip);
    return ok;
}

}} // namespace
