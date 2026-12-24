// atlas-engine: Bambu's core without its window. AGPL-3.0, linked to libslic3r of Bambu Studio 2.9.2.65.
// One process per open file. Commands come as JSON, one per line, on stdin; answers go out the same way on stdout.
#include <atomic>
#include <chrono>
#include <fstream>
#include <iostream>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <sys/resource.h>
#include <boost/log/core.hpp>
#include <nlohmann/json.hpp>
#include "libslic3r/libslic3r.h"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "rules.hpp"
using namespace Slic3r;
using json = nlohmann::json;
static std::mutex out_m;
static void say(const json &j) { std::lock_guard<std::mutex> l(out_m); std::cout << j.dump(-1, ' ', false, json::error_handler_t::replace) << std::endl; }
static double now() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
static double rss_mb() { std::ifstream f("/proc/self/statm"); long a = 0, b = 0; f >> a >> b; return b * 4096.0 / 1048576; }

struct Engine {
    Model model; DynamicPrintConfig cfg; Print print; GCodeProcessorResult res; std::thread job; std::atomic<bool> busy{false}; PlateDataPtrs plates;

    DynamicPrintConfig full() const {           // as BambuStudio.cpp from line 4767: our values over the core's defaults
        DynamicPrintConfig c = cfg; FullPrintConfig d;
        if (!c.has("enable_filament_dynamic_map")) c.set_key_value("enable_filament_dynamic_map", new ConfigOptionBool(false));
        if (!c.has("has_filament_switcher")) c.set_key_value("has_filament_switcher", new ConfigOptionBool(false));
        c.normalize_fdm();
        c.option<ConfigOptionEnum<PrinterTechnology>>("printer_technology", true)->value = ptFFF;
        d.apply(c, true); c.apply(d, true);
        size_t n = std::max<size_t>(1, c.option<ConfigOptionStrings>("filament_colour", true)->values.size());
        size_t ex = std::max<size_t>(1, c.option<ConfigOptionFloatsNullable>("nozzle_diameter") ? c.option<ConfigOptionFloatsNullable>("nozzle_diameter")->values.size() : 1);
        if (!c.has("nozzle_volume_type")) c.option<ConfigOptionEnumsGeneric>("nozzle_volume_type", true)->values.resize(ex, nvtStandard);
        auto &fm = c.option<ConfigOptionInts>("filament_map", true)->values; auto &vm = c.option<ConfigOptionInts>("filament_volume_map", true)->values;
        int nv = c.option<ConfigOptionEnumsGeneric>("nozzle_volume_type")->values.at(0);
        if (fm.size() < n) fm.resize(n, 1); if (vm.size() < n) vm.resize(n, nv);
        if (ex == 1) for (size_t i = 0; i < n; ++i) { fm[i] = 1; vm[i] = nv; }
        return c;
    }
    json open(const json &q) {
        double t = now(); ConfigSubstitutionContext sub(ForwardCompatibilitySubstitutionRule::Enable);
        std::string f = q.at("file"); bool bbs = false; Semver v; std::vector<Preset*> pre;
        cfg.clear();
        model = Model::read_from_file(f, &cfg, &sub, LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::AddDefaultInstances, &plates, &pre, &bbs, &v);
        for (const char *k : {"machine", "process", "filament"}) if (q.contains(k)) {
            std::map<std::string, std::string> kv; std::string why; DynamicPrintConfig c; c.load_from_json(q[k], sub, true, kv, why);
            if (!why.empty()) throw std::runtime_error(why); c.normalize_fdm(); cfg.apply(c, true);
        }
        if (cfg.has("post_process")) cfg.set_key_value("post_process", new ConfigOptionStrings());     // also not from a file
        size_t tri = 0; for (auto *o : model.objects) for (auto *vo : o->volumes) tri += vo->mesh().facets_count();
        if (q.value("center", false)) { auto c = full(); BoundingBoxf b(c.option<ConfigOptionPoints>("printable_area")->values); model.center_instances_around_point(b.center()); for (auto *o : model.objects) o->ensure_on_bed(); }
        return {{"objects", model.objects.size()}, {"triangles", tri}, {"plates", plates.size()}, {"project_presets", pre.size()}, {"s", now() - t}, {"mb", rss_mb()}};
    }
    json slice(const json &q) {
        double t0 = now(); auto c = full(); if (q.value("fresh", false)) print.clear();     // for print: nothing left over from an earlier slice
        for (auto *o : model.objects) for (auto *i : o->instances) i->print_volume_state = ModelInstancePVS_Inside;
        print.set_plate_index(0); print.set_plate_origin(Vec3d::Zero());     // PartPlate.cpp:2923; the core never gives it a start value
        auto st = print.apply(model, c); double t1 = now();
        std::vector<StringObjectException> w; auto e = print.validate(&w); json ws = json::array(); for (auto &x : w) ws.push_back(x.string);
        if (!e.string.empty()) return {{"error", e.string}, {"key", e.opt_key}};
        if (print.empty()) return {{"error", "nothing to slice on this plate"}};
        print.set_BBL_Printer(c.opt_string("printer_model", true).compare(0, 9, "Bambu Lab") == 0);     // BackgroundSlicingProcess.cpp:211; without it safety lines are left out
        Model::setExtruderParams(c, (int) c.option<ConfigOptionStrings>("filament_colour")->values.size()); Model::setPrintSpeedTable(c, print.config());
        print.set_status_callback([](const PrintBase::SlicingStatus &s) { if (s.percent >= 0) say({{"event", "progress"}, {"percent", s.percent}, {"text", s.text}}); });
        print.process(); double t2 = now(); res.reset();
        print.export_gcode(q.at("gcode").get<std::string>(), &res, nullptr); double t3 = now();
        float sec = res.print_statistics.modes[0].time; json g = json::object();
        for (auto &m : res.print_statistics.total_volumes_per_extruder) g[std::to_string(m.first)] = m.second * res.filament_densities.at(m.first) * 0.001;
        for (auto &x : res.warnings) ws.push_back(x.msg);
        size_t lift = 0; for (auto *o : print.objects()) for (auto *l : o->layers()) lift += l->loverhangs.size();
        json r = {{"lift_areas", lift}, {"apply", (int) st}, {"apply_s", t1 - t0}, {"process_s", t2 - t1}, {"gcode_s", t3 - t2}, {"print_seconds", sec}, {"grams", g}, {"moves", res.moves.size()}, {"warnings", ws}, {"mb", rss_mb()}};
        if (q.contains("apv")) { double t = now(); r["apv"] = write_apv(q["apv"]); r["apv_s"] = now() - t; }
        return r;
    }
    // APV1: the drawing data. "APV1", u32 length, JSON head, then the parts named in the head, each starting on 4 bytes.
    json write_apv(const std::string &file) {
        struct Row { float v[13]; bool operator==(const Row &o) const { return !memcmp(v, o.v, sizeof v); } };
        struct H { size_t operator()(const Row &r) const { size_t h = 1469598103934665603ull; auto *p = (const uint32_t *) r.v; for (int i = 0; i < 13; ++i) h = (h ^ p[i]) * 1099511628211ull; return h ^ (h >> 29); } };
        std::vector<uint16_t> pos, dt, outer; std::vector<float> nom; float speed = 1; std::vector<uint32_t> line; std::vector<float> rows; std::vector<uint32_t> row_at; json layers = json::array(), marks = json::array();
        std::unordered_map<Row, uint16_t, H> idx; const uint32_t C = 65536; size_t n = 0; uint16_t last[3] = {0, 0, 0}, ls = 0; float pt = 0, lz = -1; int layer = -1; size_t outn = 0;
        auto q16 = [](double d) { return (uint16_t) std::clamp(std::lround((d + 50) * 100), 0L, 65535L); };
        auto z16 = [](double d) { return (uint16_t) std::clamp(std::lround(d * 100), 0L, 65535L); };
        pos.reserve(res.moves.size() * 5);
        Row r; std::memset(&r, 0, sizeof r);
        auto put = [&](const Vec3f &p, uint16_t ms, uint32_t ln, bool out) {
            if (n % C == 0) { idx.clear(); row_at.push_back(rows.size() / 13); }
            auto it = idx.find(r); if (it == idx.end()) { it = idx.emplace(r, (uint16_t) idx.size()).first; rows.insert(rows.end(), r.v, r.v + 13); }
            uint16_t a[4] = {q16(p.x()), q16(p.y()), z16(p.z()), it->second};
            if (out) { uint16_t o[8] = {last[0], last[1], last[2], (uint16_t) (n / C), a[0], a[1], a[2], a[3]}; outer.insert(outer.end(), o, o + 8); ++outn; }
            double sx = (a[0] - last[0]) * .01, sy = (a[1] - last[1]) * .01, sz = (a[2] - last[2]) * .01; nom.push_back(n ? (float) std::sqrt(sx * sx + sy * sy + sz * sz) / std::max(1.f, speed) : 0.f);
            pos.insert(pos.end(), a, a + 4); dt.push_back(ms); line.push_back(ln); std::memcpy(last, a, 6); ls = a[3]; ++n;
        };
        for (auto &m : res.moves) {
            bool ex = m.type == EMoveType::Extrude; float d = m.time[0] - pt; pt = m.time[0];
            if (ex && m.extrusion_role != erCustom && std::abs(m.print_z - lz) > 1e-4) {
                if (layer >= 0) { layers.back()["end"] = n; layers.back()["t1"] = pt - d; layers.back()["o1"] = outn; }
                ++layer; lz = m.print_z; layers.push_back({{"z", lz}, {"h", m.height}, {"start", n}, {"o0", outn}, {"t0", pt - d}});
            }
            int ty = (int) m.type;
            if (m.type == EMoveType::Tool_change || m.type == EMoveType::Color_change || m.type == EMoveType::Pause_Print || m.type == EMoveType::Custom_GCode) marks.push_back({{"type", ty}, {"at", n}, {"layer", std::max(0, layer)}, {"tool", m.extruder_id}});
            if (!ex && m.type != EMoveType::Travel && m.type != EMoveType::Wipe && m.type != EMoveType::Retract && m.type != EMoveType::Unretract && m.type != EMoveType::Seam) continue;
            float v[13] = {(float) ty, ex ? (float) m.extrusion_role : 0, (float) m.extruder_id, ex ? m.width : 0, ex ? m.height : 0, m.feedrate, ex ? m.volumetric_rate() : 0, m.fan_speed, m.additional_fan_speed, m.temperature, (float) std::max(0, layer), (float) m.object_label_id, (float) m.nozzle_id};
            for (float &x : v) x = std::round(x * 1000.f) / 1000.f; std::memcpy(r.v, v, sizeof v);
            speed = m.feedrate; auto o = m.extrusion_role; bool out = ex && (o == erExternalPerimeter || o == erOverhangPerimeter || o == erTopSolidInfill || o == erBottomSurface || o == erIroning || o == erBridgeInfill || o == erBrim || o == erSkirt || o == erSupportMaterial || o == erSupportMaterialInterface || o == erSupportTransition || o == erSupportIroning || o == erWipeTower);
            // The core cuts arcs much finer than an eye can see; keep a point only where the chord would leave the arc by 0.01 mm.
            size_t ni = m.is_arc_move_with_interpolation_points() ? m.interpolation_points.size() : 0, step = 1;     // the core leaves old arc points on straight moves
            if (ni > 1) {
                double R = (m.interpolation_points[0] - m.arc_center_position).head<2>().norm(), a = (m.interpolation_points[1] - m.interpolation_points[0]).head<2>().norm();
                if (R > 0.011 && a > 1e-6) step = std::max<size_t>(1, (size_t) (2 * R * std::acos(1 - 0.01 / R) / a));
            }
            size_t k = 1; for (size_t i = step; i < ni; i += step) ++k; uint16_t ms = (uint16_t) std::min(65535.f, d * 1000.f / k);
            for (size_t i = step; i < ni; i += step) put(m.interpolation_points[i - 1], ms, m.gcode_id, out);
            put(m.position, ms, m.gcode_id, out);
        }
        if (layer >= 0) { layers.back()["end"] = n; layers.back()["t1"] = pt; layers.back()["o1"] = outn; }
        // The core keeps the time of a single move in whole seconds only (GCodeProcessor.cpp:2847, "int time"), but its totals are exact.
        // So the exact time of each layer is shared out over its moves by length and speed.
        auto &md = res.print_statistics.modes[0]; json roles = json::object(), kinds = json::object();
        for (auto &x : md.roles_times) roles[std::to_string((int) x.first)] = x.second; for (auto &x : md.moves_times) kinds[std::to_string((int) x.first)] = x.second;
        bool exact = md.layers_times.size() == layers.size(); float at_t = md.prepare_time;
        for (size_t i = 0; i < layers.size(); ++i) {
            size_t a = layers[i]["start"], b = i + 1 < layers.size() ? layers[i + 1]["start"].get<size_t>() : n; double sum = 0; for (size_t k = a; k < b; ++k) sum += nom[k];
            float T = exact ? md.layers_times[i] - (i == 0 ? md.prepare_time : 0.f) : layers[i]["t1"].get<float>() - layers[i]["t0"].get<float>(); if (T < 0) T = md.layers_times[i];
            if (exact) { layers[i]["t0"] = at_t; at_t += T; layers[i]["t1"] = at_t; }
            double f = sum > 0 ? 1000. * T / sum : 0, carry = 0; for (size_t k = a; k < b; ++k) { double w = nom[k] * f + carry; long q = std::clamp(std::lround(w), 0L, 65535L); carry = w - q; dt[k] = (uint16_t) q; }
        }
        json h = {{"exact", exact}, {"roles", roles}, {"kinds", kinds}, {"prepare", md.prepare_time}, {"v", 1}, {"moves", n}, {"outer", outn}, {"chunk", C}, {"unit", 0.01}, {"off", {-50, -50, 0}}, {"cols", {"type", "role", "tool", "width", "height", "speed", "flow", "fan", "aux", "temp", "layer", "object", "nozzle"}}, {"layers", layers}, {"marks", marks}, {"colours", res.extruder_colors}, {"seconds", md.time}, {"bed", json::array()}};
        for (auto &p : res.printable_area) h["bed"].push_back({p.x(), p.y()});
        std::vector<uint8_t> P(n * 8), D(n * 2), Ln(n * 4), W(rows.size() * 4);
        { uint16_t l[3] = {0, 0, 0}; for (size_t i = 0; i < n; ++i) { for (int c = 0; c < 3; ++c) { int16_t d = (int16_t) (pos[i * 4 + c] - l[c]); l[c] = pos[i * 4 + c]; uint16_t z = (uint16_t) ((d << 1) ^ (d >> 15)); P[c * 2 * n + i] = z & 255; P[(c * 2 + 1) * n + i] = z >> 8; } P[6 * n + i] = pos[i * 4 + 3] & 255; P[7 * n + i] = pos[i * 4 + 3] >> 8; D[i] = dt[i] & 255; D[n + i] = dt[i] >> 8; }
          uint32_t p = 0; for (size_t i = 0; i < n; ++i) { int32_t d = (int32_t) (line[i] - p); p = line[i]; uint32_t z = ((uint32_t) d << 1) ^ (uint32_t) (d >> 31); for (int b = 0; b < 4; ++b) Ln[b * n + i] = z >> (8 * b); } }
        { size_t R = rows.size() / 13; auto *u = (const uint32_t *) rows.data(); for (size_t c = 0; c < 13; ++c) { uint32_t p = 0; for (size_t i = 0; i < R; ++i) { uint32_t z = u[i * 13 + c] ^ p; p = u[i * 13 + c]; for (int b = 0; b < 4; ++b) W[(c * 4 + b) * R + i] = z >> (8 * b); } } }
        h["v"] = 2;
        std::vector<std::pair<const char *, std::pair<const void *, size_t>>> part = {{"pos", {P.data(), P.size()}}, {"rows", {W.data(), W.size()}}, {"rowat", {row_at.data(), row_at.size() * 4}}, {"dt", {D.data(), D.size()}}, {"line", {Ln.data(), Ln.size()}}};
        size_t at = 0; for (auto &p : part) { h["parts"][p.first] = {at, p.second.second}; at += (p.second.second + 3) & ~size_t(3); }
        std::string s = h.dump(); while (s.size() % 4) s += ' '; uint32_t len = s.size(); std::ofstream f(file, std::ios::binary); f.write("APV1", 4); f.write((char *) &len, 4); f << s; const char zero[4] = {};
        for (auto &p : part) { f.write((const char *) p.second.first, p.second.second); f.write(zero, (4 - p.second.second % 4) % 4); }
        return {{"moves", n}, {"outer", outn}, {"rows", rows.size() / 13}, {"layers", layer + 1}, {"bytes", 8 + len + at}};
    }
    // Scripts would run programs on the server, so they can't be set at all.
    static void put(DynamicPrintConfig &c, const json &v) { ConfigSubstitutionContext sub(ForwardCompatibilitySubstitutionRule::Disable); for (auto &[k, x] : v.items()) { if (k == "post_process") throw std::runtime_error("Post-processing scripts are not allowed here."); if (!print_config_def.has(k)) throw std::runtime_error("There is no setting " + k + "."); c.set_deserialize(k, x.get<std::string>(), sub); } }
    json set(const json &q) { put(cfg, q.at("values")); return json::object(); }
    // Reads finished G-code (from a sliced file) for the viewer. Nothing is sliced.
    json read(const json &q) { GCodeProcessor g; g.process_file(q.at("gcode").get<std::string>()); res = g.extract_result(); DynamicPrintConfig c; try { c.load_from_gcode_file(q.at("gcode").get<std::string>(), ForwardCompatibilitySubstitutionRule::EnableSilent); if (auto *o = c.option<ConfigOptionStrings>("filament_colour")) res.extruder_colors = o->values; } catch (std::exception &) {}
        if (res.moves.size() < 2) return {{"error", "There are no moves in this file."}}; json r = write_apv(q.at("apv")); r["mb"] = rss_mb(); return r; }
    // The model itself for the page: "MSH1", u32 length, JSON head, then points (float32 x 3, on the plate) and triangles (uint32 x 3).
    json mesh(const json &q) {
        auto c = full(); auto cols = c.option<ConfigOptionStrings>("filament_colour")->values; auto *ni = c.option<ConfigOptionStrings>("filament_settings_id"); std::vector<std::string> names; if (ni) names = ni->values; std::vector<float> v; std::vector<uint32_t> t; json parts = json::array();
        for (auto *o : model.objects) for (auto *in : o->instances) for (auto *vo : o->volumes) if (vo->is_model_part()) {
            Transform3f m = (in->get_matrix() * vo->get_matrix()).cast<float>(); uint32_t base = v.size() / 3; size_t t0 = t.size(); auto &I = vo->mesh().its; bool flip = m.linear().determinant() < 0;
            for (auto &x : I.vertices) { Vec3f w = m * x; v.insert(v.end(), {w.x(), w.y(), w.z()}); } for (auto &f : I.indices) t.insert(t.end(), {base + f[0], base + f[flip ? 2 : 1], base + f[flip ? 1 : 2]});
            int e = std::max(1, vo->extruder_id()); parts.push_back({{"name", o->name}, {"start", t0}, {"count", t.size() - t0}, {"colour", e <= (int) cols.size() ? cols[e - 1] : "#00AE42"}, {"filament", e <= (int) names.size() ? names[e - 1] : ""}});
        }
        json h = {{"parts", parts}, {"points", v.size() / 3}, {"triangles", t.size() / 3}, {"bed", json::array()}, {"printer", c.opt_string("printer_model", true)}}; for (auto &p : c.option<ConfigOptionPoints>("printable_area")->values) h["bed"].push_back({p.x(), p.y()});
        std::string s = h.dump(-1, ' ', false, json::error_handler_t::replace); while (s.size() % 4) s += ' '; uint32_t n = s.size(); std::ofstream f(q.at("file").get<std::string>(), std::ios::binary); f.write("MSH1", 4); f.write((char *) &n, 4); f << s; f.write((char *) v.data(), v.size() * 4); f.write((char *) t.data(), t.size() * 4);
        return {{"triangles", t.size() / 3}, {"bytes", 8 + n + v.size() * 4 + t.size() * 4}};
    }
    // A plate picture drawn by the processor alone: no window, no graphics card. Rows go from the bottom up, as bbs_3mf.cpp expects.
    ThumbnailData picture(const PlateData *pl, unsigned size, bool top, bool light, bool pick = false) const {
        const int S = pick ? 1 : 3, N = size * S; std::vector<float> z(N * N, -1e30f), rgb(N * N * 3, 0.f); auto cols = full().option<ConfigOptionStrings>("filament_colour")->values;
        Vec3f d = top ? Vec3f(0, 0, 1) : Vec3f(Vec3f(-0.55f, -0.62f, 0.56f).normalized()), r = top ? Vec3f(1, 0, 0) : Vec3f(Vec3f(0, 0, 1).cross(d).normalized()), u = d.cross(r);
        struct Part { const indexed_triangle_set *its; Transform3f t; Vec3f c; }; std::vector<Part> parts; BoundingBoxf b; std::vector<Vec3f> v;
        auto on = [&](size_t o, size_t i) { if (!pl || pl->objects_and_instances.empty()) return true; for (auto &x : pl->objects_and_instances) if (x.first == (int) o && x.second == (int) i) return true; return false; };
        for (size_t o = 0; o < model.objects.size(); ++o) for (size_t i = 0; i < model.objects[o]->instances.size(); ++i) if (on(o, i)) for (auto *vo : model.objects[o]->volumes) if (vo->is_model_part()) {
            int e = std::max(1, vo->extruder_id()); std::string h = e <= (int) cols.size() ? cols[e - 1] : "#00AE42"; unsigned q = 0; sscanf(h.c_str(), "#%6x", &q); if (h.size() > 7) q = strtoul(h.substr(1, 6).c_str(), nullptr, 16);
            if (pick) { auto *in = model.objects[o]->instances[i]; unsigned id = (in->loaded_id > 0 ? (unsigned) in->loaded_id : (unsigned) in->id().id) & 0xFFFFFF; q = (id & 255) << 16 | (id & 0xFF00) | id >> 16; }     // the part number as a colour, low byte in red (GLCanvas3D.cpp, for_picking)
            parts.push_back({&vo->mesh().its, (model.objects[o]->instances[i]->get_matrix() * vo->get_matrix()).cast<float>(), Vec3f((q >> 16) & 255, (q >> 8) & 255, q & 255) / 255.f});
        }
        for (auto &p : parts) for (auto &x : p.its->vertices) { Vec3f w = p.t * x; b.merge(Vec2d(w.dot(r), w.dot(u))); }
        ThumbnailData out; out.set(size, size); if (parts.empty()) return out;
        float k = N * .9f / std::max(1e-3, std::max(b.size().x(), b.size().y())); Vec2f m = b.center().cast<float>(); Vec3f L = (top ? Vec3f(-.35f, -.45f, .82f) : Vec3f(-.25f, -.75f, .62f)).normalized();
        for (auto &p : parts) {
            v.resize(p.its->vertices.size()); for (size_t i = 0; i < v.size(); ++i) { Vec3f w = p.t * p.its->vertices[i]; v[i] = Vec3f((w.dot(r) - m.x()) * k + N * .5f, (w.dot(u) - m.y()) * k + N * .5f, w.dot(d) * k); }
            for (auto &f : p.its->indices) {
                const Vec3f &A = v[f[0]], &B = v[f[1]], &C = v[f[2]]; float ar = (B.x() - A.x()) * (C.y() - A.y()) - (B.y() - A.y()) * (C.x() - A.x()); if (std::abs(ar) < 1e-9f) continue;
                Vec3f n = (B - A).cross(C - A).normalized(); if (n.z() < 0) n = -n; Vec3f wn = r * n.x() + u * n.y() + d * n.z(); float l = light ? .34f + .62f * std::max(0.f, wn.dot(L)) + .16f * std::max(0.f, wn.z()) : 1.f;
                int x0 = std::max(0, (int) std::floor(std::min({A.x(), B.x(), C.x()}))), x1 = std::min(N - 1, (int) std::ceil(std::max({A.x(), B.x(), C.x()}))), y0 = std::max(0, (int) std::floor(std::min({A.y(), B.y(), C.y()}))), y1 = std::min(N - 1, (int) std::ceil(std::max({A.y(), B.y(), C.y()})));
                for (int y = y0; y <= y1; ++y) for (int x = x0; x <= x1; ++x) {
                    float px = x + .5f, py = y + .5f, w0 = ((B.x() - px) * (C.y() - py) - (B.y() - py) * (C.x() - px)) / ar, w1 = ((C.x() - px) * (A.y() - py) - (C.y() - py) * (A.x() - px)) / ar, w2 = 1 - w0 - w1;
                    if (w0 < 0 || w1 < 0 || w2 < 0) continue; float zz = w0 * A.z() + w1 * B.z() + w2 * C.z(); size_t i = size_t(y) * N + x; if (zz <= z[i]) continue; z[i] = zz; for (int c = 0; c < 3; ++c) rgb[i * 3 + c] = std::min(1.f, p.c[c] * l + (light ? .03f : 0.f));
                }
            }
        }
        for (unsigned y = 0; y < size; ++y) for (unsigned x = 0; x < size; ++x) { float a = 0, q[3] = {0, 0, 0}; for (int j = 0; j < S; ++j) for (int i = 0; i < S; ++i) { size_t k2 = size_t(y * S + j) * N + x * S + i; if (z[k2] > -1e29f) { ++a; for (int c = 0; c < 3; ++c) q[c] += rgb[k2 * 3 + c]; } } auto *o = &out.pixels[(y * size + x) * 4]; for (int c = 0; c < 3; ++c) o[c] = a > 0 ? (unsigned char) std::lround(255 * q[c] / a) : 0; o[3] = (unsigned char) std::lround(255 * a / (S * S)); }
        return out;
    }
    // Saves the project with its sliced plate and pictures, the way the command line does it (BambuStudio.cpp:9551 and on).
    json save(const json &q) {
        double t = now(); if (plates.empty()) { plates.push_back(new PlateData()); plates[0]->plate_index = 0; for (size_t o = 0; o < model.objects.size(); ++o) for (size_t i = 0; i < model.objects[o]->instances.size(); ++i) plates[0]->objects_and_instances.emplace_back(o, i); }
        std::vector<ThumbnailData> iso, flat, top, pick; for (auto *p : plates) { iso.push_back(picture(p, 512, false, true)); flat.push_back(picture(p, 512, false, false)); top.push_back(picture(p, 512, true, true)); pick.push_back(picture(p, 512, true, false, true)); } double pic = now() - t;
        auto c = full(); if (q.contains("gcode")) {
            // What the window code fills in: PartPlate.cpp:7530-7590 and Plater.cpp:28708-28733. A fresh list, or the filament would stand there twice.
            auto *p = plates[0]; auto &st = res.print_statistics; p->slice_filaments_info.clear(); p->gcode_file = q["gcode"].get<std::string>(); p->is_sliced_valid = true; p->gcode_prediction = std::to_string((int) st.modes[0].time);
            p->toolpath_outside = res.toolpath_outside; p->timelapse_warning_code = res.timelapse_warning_code; p->is_label_object_enabled = res.label_object_enabled; p->limit_filament_maps = res.limit_filament_maps; p->layer_filaments = res.layer_filaments;
            p->filament_change_sequence = res.filament_change_sequence; p->nozzle_change_sequence = res.nozzle_change_sequence; p->optimal_assignment = res.optimal_assignment; p->pause_printing = res.pause_printing; p->first_layer_time = std::to_string(res.initial_layer_time);
            char w[32]; snprintf(w, sizeof w, "%.2f", print.print_statistics().total_weight); p->gcode_weight = w; p->is_support_used = print.is_support_used(); p->support_material_on_wipe_tower = print.support_material_on_wipe_tower(); p->filament_maps = print.get_filament_maps();
            p->parse_filament_info(&res); auto *col = c.option<ConfigOptionStrings>("filament_colour"), *fid = c.option<ConfigOptionStrings>("filament_ids"); if (auto *n = c.option<ConfigOptionFloatsNullable>("nozzle_diameter")) p->nozzle_diameters = n->serialize();
            for (auto &x : p->slice_filaments_info) { std::string shown; x.type = c.get_filament_type(shown, x.id); x.filament_id = fid ? fid->get_at(x.id) : ""; x.color = col ? col->get_at(x.id) : "#FFFFFF"; }
            std::ifstream mf(resources_dir() + "/profiles/BBL/machine/" + c.opt_string("printer_model", true) + ".json"); if (mf) { auto j = json::parse(mf, nullptr, false); if (j.is_object()) p->printer_model_id = j.value("model_id", ""); }
            if (p->objects_and_instances.empty()) for (size_t o = 0; o < model.objects.size(); ++o) for (size_t i = 0; i < model.objects[o]->instances.size(); ++i) p->objects_and_instances.emplace_back(o, i);     // one plate only so far
        }
        StoreParams s; std::string f = q.at("file"); s.path = f.c_str(); s.model = &model; s.plate_data_list = plates; s.config = &c; for (auto &x : iso) s.thumbnail_data.push_back(&x); for (auto &x : flat) s.no_light_thumbnail_data.push_back(&x); for (auto &x : top) s.top_thumbnail_data.push_back(&x); for (auto &x : pick) s.pick_thumbnail_data.push_back(&x);
        s.strategy = SaveStrategy::Silence | SaveStrategy::WithGcode | SaveStrategy::SplitModel | SaveStrategy::UseLoadedId | SaveStrategy::ShareMesh | SaveStrategy::Zip64;
        bool ok = store_bbs_3mf(s); json r = {{"saved", ok}, {"pictures_ms", pic * 1000}, {"plates", plates.size()}}; if (!ok) r["error"] = "could not save"; return r;
    }
    json do_(const std::string &op, const json &q) {
        if (op == "open") return open(q); if (op == "slice") return slice(q); if (op == "set") return set(q); if (op == "screen") { auto c = full(); return {{"pages", rules_screen(c)}}; }
        if (op == "rules") {     // what the page must show is everything that is different from before, also what the core straightens out by itself
            DynamicPrintConfig before = full(), c = before; if (q.contains("values")) put(c, q["values"]); json r = rules_run(c, q.value("answers", std::vector<bool>())); if (r.contains("question")) return r;     // nothing is kept before the answer
            c.normalize_fdm(); json ch = json::object(); for (auto &k : before.diff(c)) { ch[k] = c.opt_serialize(k); cfg.set_key_value(k, c.option(k)->clone()); } r["changed"] = ch; return r;
        }
        if (op == "read") return read(q); if (op == "mesh") return mesh(q); if (op == "save") return save(q);
        if (op == "settings") { json a; auto c = full(); for (auto &k : c.keys()) a[k] = c.opt_serialize(k); return a; }
        throw std::runtime_error("unknown command");
    }
};
int main(int c, char **v) {
    std::string r = c > 1 ? v[1] : "resources"; set_resources_dir(r); set_var_dir(r + "/images"); set_local_dir(r + "/i18n"); set_sys_shapes_dir(r + "/shapes"); set_data_dir("/tmp/atlas-engine"); set_temporary_dir("/tmp"); set_logging_level(1);
    Engine e; std::string l;
    while (std::getline(std::cin, l)) {
        json q; try { q = json::parse(l); } catch (...) { say({{"error", "not JSON"}}); continue; }
        std::string op = q.value("op", ""); auto id = q.value("id", 0);
        if (op == "cancel") { e.print.cancel(); say({{"id", id}, {"ok", true}}); continue; }
        if (e.job.joinable()) { if (e.busy && op != "wait") { say({{"id", id}, {"error", "busy"}}); continue; } e.job.join(); }
        if (op == "wait") { say({{"id", id}, {"ok", true}}); continue; }
        e.busy = true;
        e.job = std::thread([&e, q, op, id] {
            json a; double t = now(); try { a = e.do_(op, q); } catch (CanceledException &) { a = {{"cancelled", true}}; } catch (std::exception &x) { a = {{"error", x.what()}}; }
            if (a.contains("cancelled")) e.print.restart();
            a["id"] = id; a["op"] = op; a["total_s"] = now() - t; e.busy = false; say(a);
        });
        if (!q.value("async", false)) e.job.join();
    }
    if (e.job.joinable()) e.job.join();
    std::cout.flush(); _exit(0);
}
