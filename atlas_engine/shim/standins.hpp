// Stand-ins for the few window things Bambu's settings rules touch (ConfigManipulation.cpp and TabPrint::build), so that those can be
// compiled here UNCHANGED. A message box does not open: a notice is collected, a question stops the change until the page sends an answer.
#pragma once
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <fstream>
#include <boost/any.hpp>
#include <nlohmann/json.hpp>
#include "libslic3r/libslic3r.h"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/format.hpp"
struct wxCharBuf { std::string s; const char *data() const { return s.c_str(); } operator const char *() const { return s.c_str(); } };
class wxString : public std::string {
public:
    wxString() {} wxString(const char *c) : std::string(c ? c : "") {} wxString(const std::string &s) : std::string(s) {}
    static wxString FromUTF8(const char *c) { return wxString(c); } static wxString FromUTF8(const std::string &c) { return wxString(c); } wxCharBuf ToUTF8() const { return {*this}; } wxCharBuf utf8_str() const { return {*this}; } std::string ToStdString() const { return *this; }
    template<class... A> static wxString Format(const wxString &f, A... a) { char b[2000]; snprintf(b, sizeof b, f.c_str(), a...); return wxString(b); }
};
struct wxWindow { template<class F> void CallAfter(F f) { f(); } }; constexpr long wxICON_WARNING = 1, wxICON_INFORMATION = 2, wxOK = 4, wxYES = 8, wxNO = 16, wxYES_NO = 24, wxCANCEL = 32; constexpr int wxID_OK = 1, wxID_YES = 2, wxID_NO = 3;
#ifndef L
#define L(s) (s)
#endif
#undef _L
#define _L(s) wxString(s)
inline wxString _(const std::string &s) { return wxString(s); }
namespace Slic3r { namespace GUI {
struct NeedAnswer { std::string text; bool yes_no; };
struct Talk { std::vector<bool> answers; size_t at = 0; std::vector<std::string> notes; };
inline Talk &talk() { static Talk t; return t; }
struct MessageDialog { std::string t; long s; MessageDialog(wxWindow *, const wxString &text, const wxString & = "", long style = wxOK) : t(text), s(style) {}
    int ShowModal() { auto &k = talk(); if (!(s & wxYES)) { k.notes.push_back(t); return wxID_OK; } if (k.at < k.answers.size()) return k.answers[k.at++] ? wxID_YES : wxID_NO; throw NeedAnswer{t, true}; } };
using WarningDialog = MessageDialog; enum class AlertButtonRole { Primary, Secondary, Cancel, Accept, Destructive };
struct AlertDialog { std::string t; template<class... A> AlertDialog(wxWindow *, const wxString &a, const wxString &b = "", A &&...) : t(b.empty() ? std::string(a) : std::string(a) + "\n" + std::string(b)) {} template<class... A> void AddButton(A &&...) {} int ShowModal() { talk().notes.push_back(t); return wxID_OK; } };
inline void show_error(wxWindow *, const wxString &m) { talk().notes.push_back(m); }
struct PlateS { DynamicPrintConfig c; DynamicPrintConfig *config() { return &c; } };
struct PartPlateListS { std::vector<PlateS *> p; std::vector<PlateS *> &get_plate_list() { return p; } };
struct Plater : wxWindow { PartPlateListS l; Model mod; Model &model() { return mod; } DynamicPrintConfig *conf = nullptr; PartPlateListS &get_partplate_list() { return l; } const DynamicPrintConfig *config() const { return conf; } };
struct App { PresetBundle *preset_bundle = nullptr; Plater pl; Plater *plater() { return &pl; } bool initialized() const { return true; } };
inline App &wxGetApp() { static App a; return a; }
template<class... A> wxString format_wxstr(const std::string &f, const A &...a) { boost::format m(f); (void) std::initializer_list<int>{((void) (m % a), 0)...}; return wxString(m.str()); }
}
struct DevPrinterConfigUtil { static bool support_wrapping_detection(const std::string &t) { if (t.empty()) return false; std::ifstream f(resources_dir() + "/printers/" + t + ".json"); auto j = nlohmann::json::parse(f, nullptr, false); return j.is_object() && j.contains("00.00.00.00") && j["00.00.00.00"].value("support_wrapping_detection", false); } };
namespace GUI { bool has_filaments(const std::vector<std::string> &); bool is_soluble_filament(int); bool is_support_filament(int, bool = true);
/* what TabPrint::build() writes into: pages, groups, lines */
struct Option { ConfigOptionDef opt; std::string opt_id; int index = -1; };
struct Line { wxString label, tip; std::string label_path; bool nozzle_diameter_mirror = false, multi_nozzle_auto = false, sub = false; std::vector<Option> o; Line() {} Line(const wxString &l, const wxString &t) : label(l), tip(t) {} void append_option(const Option &x) { o.push_back(x); } };
struct Group { std::string title; int label_width = 0; std::vector<Line> lines; std::function<void(const t_config_option_key &, const boost::any &)> m_on_change; std::function<DynamicPrintConfig *(const std::string &)> m_redirect_config; std::function<DynamicPrintConfig()> m_get_initial_config, m_get_sys_config;
    Option get_option(const std::string &k, int i = -1) { Option x; x.opt_id = k; x.index = i; if (auto *d = print_config_def.get(k)) x.opt = *d; return x; }
    Line create_single_option_line(const Option &x, const std::string &p = "") { Line l(x.opt.label, x.opt.tooltip); l.label_path = p; l.append_option(x); return l; } Line create_single_option_line(const std::string &k, const std::string &p = "", int i = -1) { return create_single_option_line(get_option(k, i), p); }
    void append_line(const Line &l) { lines.push_back(l); } void append_single_option_line(const Option &x, const std::string &p = "") { append_line(create_single_option_line(x, p)); }
    void append_single_option_line(const std::string &k, const std::string &p = "", int i = -1, bool sub = false) { Line l = create_single_option_line(k, p, i); l.sub = sub; append_line(l); } };
using ConfigOptionsGroupShp = std::shared_ptr<Group>;
struct Page { std::string title; std::vector<ConfigOptionsGroupShp> groups; ConfigOptionsGroupShp new_optgroup(const std::string &t, const wchar_t *, int = -1) { groups.push_back(std::make_shared<Group>()); groups.back()->title = t; return groups.back(); } ConfigOptionsGroupShp new_optgroup(const std::string &t, const char * = "", int = -1) { return new_optgroup(t, L""); } };
struct TabPrint { PresetBundle *m_preset_bundle = nullptr; void *m_presets = nullptr; Preset::Type m_type = Preset::TYPE_PRINT; std::vector<std::shared_ptr<Page>> pages; void load_initial_data() {} std::shared_ptr<Page> add_options_page(const std::string &t, const std::string &) { pages.push_back(std::make_shared<Page>()); pages.back()->title = t; return pages.back(); } void build(); };
template<class... A> void validate_custom_note_cb(A &&...) {}
}}
