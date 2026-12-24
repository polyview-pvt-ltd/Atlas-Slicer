// Runs Bambu's own settings rules and lays out its own settings pages, both compiled from Bambu's files without a change (see gen.py).
#include "standins.hpp"
#include "gen/ConfigManipulation.cpp"
#include "rules.hpp"
using std::string;
namespace Slic3r { namespace GUI {
#include "gen/support_kind.inc"
#include "gen/tab_print.inc"
}}
using namespace Slic3r; using json = nlohmann::json;
static PresetBundle &bundle(const DynamicPrintConfig &c) {
    static PresetBundle *b = nullptr; if (!b) { b = new PresetBundle(); GUI::wxGetApp().preset_bundle = b; }
    std::string m = c.opt_string("printer_model"); b->vendors.clear(); std::ifstream f(resources_dir() + "/profiles/BBL/machine/" + m + ".json"); auto j = json::parse(f, nullptr, false);
    if (j.is_object()) { VendorProfile v("BBL"); VendorProfile::PrinterModel p; p.id = p.name = m; p.model_id = j.value("model_id", ""); v.models.push_back(p); b->vendors.emplace("BBL", v); }
    b->printers.get_edited_preset().config.apply(c, true); b->prints.get_edited_preset().config.apply(c, true); b->prints.get_selected_preset().config.apply(c, true);
    b->filament_presets.assign(std::max<size_t>(1, c.option<ConfigOptionStrings>("filament_colour")->values.size()), b->filaments.get_edited_preset().name); return *b;
}
json rules_run(DynamicPrintConfig &c, const std::vector<bool> &answers) {
    using namespace GUI; bundle(c); auto &k = talk(); k = Talk{}; k.answers = answers; DynamicPrintConfig work = c; json lines = json::object(), fields = json::object();
    ConfigManipulation m([] {}, [&](const std::string &o, bool on, int) { fields[o] = on; }, [&](const std::string &o, bool on, int) { lines[o] = on; }, nullptr);
    m.set_is_BBL_Printer(c.opt_string("printer_model").compare(0, 9, "Bambu Lab") == 0);
    try { m.update_print_fff_config(&work, true, false); m.toggle_print_fff_options(&work, 0, true); } catch (NeedAnswer &q) { return {{"question", q.text}, {"notes", k.notes}}; }
    json ch = json::object(); for (auto &x : c.diff(work)) ch[x] = work.opt_serialize(x); c = work; return {{"changed", ch}, {"notes", k.notes}, {"line", lines}, {"field", fields}};
}
json rules_screen(const DynamicPrintConfig &c) {
    GUI::TabPrint t; t.m_preset_bundle = &bundle(c); t.build(); json P = json::array();
    for (auto &p : t.pages) { json G = json::array(); for (auto &g : p->groups) { json Ls = json::array(); for (auto &l : g->lines) { if (!l.o.empty() && l.o[0].opt_id == "post_process") continue; json O = json::array(); for (auto &o : l.o) { auto &d = o.opt; json x = {{"key", o.opt_id}, {"label", d.full_label.empty() ? d.label : d.full_label}, {"unit", d.sidetext}, {"mode", (int) d.mode}, {"type", (int) d.type}, {"tick", (d.type & ~coVectorType) == coBool}, {"list", (d.type & coVectorType) != 0}, {"code", d.is_code}};
        if (d.min > -1e6 && d.min != INT_MIN) x["min"] = d.min; if (d.max < 1e6 && d.max != INT_MAX) x["max"] = d.max; if (!d.enum_values.empty()) { x["values"] = d.enum_values; x["labels"] = d.enum_labels; } if (c.has(o.opt_id)) x["value"] = c.opt_serialize(o.opt_id); O.push_back(x); }
        Ls.push_back({{"label", l.label}, {"tip", l.tip}, {"sub", l.sub}, {"wiki", l.label_path}, {"options", O}}); } if (!Ls.empty()) G.push_back({{"title", g->title}, {"lines", Ls}}); } P.push_back({{"title", p->title}, {"groups", G}}); }
    return P;
}
