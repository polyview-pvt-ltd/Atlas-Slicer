#include "AtlasDialog.hpp"
#include "AtlasAccount.hpp"

#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <wx/dialog.h>
#include <wx/panel.h>
#include <wx/sizer.h>
#include <wx/timer.h>
#include <wx/utils.h>

#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_Utils.hpp"
#include "slic3r/GUI/Widgets/Button.hpp"
#include "slic3r/GUI/Widgets/Label.hpp"
#include "slic3r/GUI/Widgets/StateColor.hpp"

namespace Slic3r { namespace Atlas {

using GUI::wxGetApp;

// A label that was made empty keeps that small size on Linux, and its text is then cut off: say how big it must be.
static void fit_text(wxWindow *l)
{
    const wxSize s = l->GetTextExtent(l->GetLabel());
    l->SetMinSize(wxSize(s.x + l->FromDIP(6), s.y + l->FromDIP(4)));
}

static wxString u8(const std::string &s) { return wxString::FromUTF8(s.c_str()); }

// What the worker thread and the window share. The window may be closed while ATLAS is still answering, so the thread
// never touches the window: the window looks here a few times a second.
struct Work
{
    std::mutex  lock;
    bool        cancelled{false}, begun{false}, finished{false}, ok{false};
    SignIn      link;
    std::string error;
};

// The same for a short question to ATLAS: is the sign-in still good, was the sign-out heard.
struct Answer
{
    std::mutex lock;
    bool       done{false}, reached{false};
    void       set(bool r) { std::lock_guard<std::mutex> l(lock); done = true; reached = r; }
    bool       get(bool &r) { std::lock_guard<std::mutex> l(lock); r = reached; return done; }
};

// Work on a thread of its own. Whatever goes wrong in it, Studio goes on: an open project is worth more than ATLAS.
template<class F, class G> static void in_background(F work, G failed)
{
    std::thread([work, failed] { try { work(); } catch (...) { failed(); } }).detach();
}

static void run_sign_in(std::shared_ptr<Work> w, std::string address, std::string pc)
{
    SignIn      s;
    std::string error;
    s.address = address;
    const bool  ok = Account::get().begin(s, pc, error);
    {
        std::lock_guard<std::mutex> l(w->lock);
        w->link = s; w->error = error; w->begun = ok; w->finished = !ok;
    }
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(std::min(std::max(s.seconds, 30), 900) + 60); // a code typed at the last moment
    while (ok) {
        for (int i = 0; i < 30; ++i) { // 3 seconds, but a cancel is heard at once
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            std::lock_guard<std::mutex> l(w->lock);
            if (w->cancelled) return;
        }
        std::string token;
        Person      who;
        const auto  p = Account::get().poll(s, token, who);
        if (p == Account::Poll::Waiting && std::chrono::steady_clock::now() < end) continue;
        bool cancelled;
        {
            std::lock_guard<std::mutex> l(w->lock);
            cancelled = w->cancelled;
            if (!cancelled) {
                if (p == Account::Poll::Done) { Account::get().keep(s.address, token, who); w->ok = true; }
                else w->error = "The sign-in was not finished in time. Try again.";
                w->finished = true;
            }
        }
        if (cancelled) Account::end_token(s.address, token); // closed at the last moment: leave no open sign-in behind
        return;
    }
}

class AccountDialog : public GUI::DPIDialog
{
public:
    AccountDialog(wxWindow *parent)
        : GUI::DPIDialog(parent, wxID_ANY, "ATLAS", wxDefaultPosition, wxDefaultSize, wxCAPTION | wxCLOSE_BOX), m_timer(this)
    {
        SetBackgroundColour(*wxWHITE);
        auto *top = new wxBoxSizer(wxVERTICAL);
        m_title = new Label(this, Label::Head_16, wxEmptyString);
        m_text  = new Label(this, Label::Body_13, wxEmptyString);
        m_code  = new Label(this, Label::Head_24, wxEmptyString);
        m_note  = new Label(this, Label::Body_13, wxEmptyString);
        top->Add(m_title, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(24));
        top->Add(m_text, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(24));
        top->Add(m_code, 0, wxALIGN_CENTER | wxTOP, FromDIP(18));
        top->Add(m_note, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(24));
        auto *row = new wxBoxSizer(wxHORIZONTAL);
        m_main  = button(true);
        m_close = button(false);
        row->AddStretchSpacer();
        row->Add(m_close, 0, wxRIGHT, FromDIP(8));
        row->Add(m_main, 0);
        top->Add(row, 0, wxEXPAND | wxALL, FromDIP(24));
        SetSizer(top);
        m_close->Bind(wxEVT_BUTTON, [this](auto &) { EndModal(wxID_CANCEL); });
        m_main->Bind(wxEVT_BUTTON, [this](auto &) { on_main(); });
        Bind(wxEVT_TIMER, [this](auto &) { look(); });
        show_state();
        CentreOnParent();
        wxGetApp().UpdateDlgDarkUI(this);
    }
    ~AccountDialog() override { cancel(); }
    void on_dpi_changed(const wxRect &) override { m_main->Rescale(); m_close->Rescale(); arrange(); }

private:
    Button *button(bool main)
    {
        auto *b = new Button(this, wxEmptyString);
        if (main) {
            b->SetBackgroundColor(StateColor(std::pair<wxColour, int>(wxColour(224, 74, 17), StateColor::Pressed),
                std::pair<wxColour, int>(wxColour(224, 74, 18), StateColor::Hovered), std::pair<wxColour, int>(wxColour(255, 91, 33), StateColor::Normal)));
            b->SetBorderColor(wxColour(255, 91, 33));
            b->SetTextColor(StateColor::darkModeColorFor("#FFFFFE"));
        }
        b->SetMinSize(wxSize(-1, FromDIP(32)));
        b->SetCornerRadius(FromDIP(4));
        return b;
    }
    void arrange()
    {
        for (auto *l : {m_text, m_note}) l->Wrap(FromDIP(400));
        for (auto *l : {m_text, m_code, m_note}) l->Show(!l->GetLabel().empty());
        fit_text(m_title); fit_text(m_code);
        m_main->Show(!m_main->GetLabel().empty());
        GetSizer()->SetMinSize(wxSize(FromDIP(448), -1));
        Layout(); Fit(); Refresh();
    }
    void say(const wxString &title, const wxString &text, const wxString &code, const wxString &note, const wxString &main, const wxString &close)
    {
        m_title->SetLabel(title); m_text->SetLabel(text); m_code->SetLabel(code); m_note->SetLabel(note);
        m_main->SetLabel(main); m_close->SetLabel(close);
        arrange();
    }
    void show_state(const wxString &note = {})
    {
        const Person p = Account::get().person();
        m_step = p.ok() ? Step::In : Step::Out;
        if (p.ok())
            say("Signed in to ATLAS", "Prints sent from this computer are written down in ATLAS under the name " + u8(p.name) + ".", {}, note, "Sign out", "Close");
        else
            say("Sign in to ATLAS", "ATLAS keeps the print log: who printed what, and what it cost. Your browser opens, and you sign in there. This is not your Bambu account.",
                {}, note, "Sign in to ATLAS", "Close");
    }
    void on_main()
    {
        if (m_step == Step::Out) {
            m_step = Step::Starting;
            m_work = std::make_shared<Work>();
            say("Sign in to ATLAS", "Asking ATLAS…", {}, {}, {}, "Cancel");
            m_out.reset();
            in_background([w = m_work, a = Account::get().address(), pc = wxGetHostName().utf8_string()] { run_sign_in(w, a, pc); },
                [w = m_work] { std::lock_guard<std::mutex> l(w->lock); w->error = "Something went wrong. Try again."; w->finished = true; });
            m_timer.Start(200);
        } else if (m_step == Step::Code) {
            open_browser();
        } else if (m_step == Step::In) {
            std::string       address;
            const std::string token = Account::get().forget(address);
            m_out = std::make_shared<Answer>();
            in_background([address, token, out = m_out] { out->set(Account::end_token(address, token)); }, [out = m_out] { out->set(false); });
            show_state("You are signed out.");
            m_timer.Start(200);
        }
    }
    void open_browser() { wxLaunchDefaultBrowser(u8(m_link.address + "/#connect/" + m_link.id)); }
    void look()
    {
        bool heard;
        if (m_out && m_out->get(heard)) {
            m_out.reset(); m_timer.Stop();
            if (!heard) show_state("Signed out here, but ATLAS could not be told. In ATLAS, open Computers and disconnect this computer.");
        }
        if (!m_work) return;
        bool        begun, finished, ok;
        std::string error;
        {
            std::lock_guard<std::mutex> l(m_work->lock);
            begun = m_work->begun; finished = m_work->finished; ok = m_work->ok; error = m_work->error; m_link = m_work->link;
        }
        if (finished) {
            m_timer.Stop(); m_work.reset();
            show_state(ok ? wxString() : u8(error));
        } else if (begun && m_step == Step::Starting) {
            m_step = Step::Code;
            say("Type this code in your browser", "Your browser has opened ATLAS. Sign in there if it asks, then type this code:", u8(m_link.code),
                "This window goes on by itself. The code works for 5 minutes.", "Open the browser again", "Cancel");
            open_browser();
        }
    }
    void cancel()
    {
        m_timer.Stop();
        if (m_work) { std::lock_guard<std::mutex> l(m_work->lock); m_work->cancelled = true; }
    }

    enum class Step { Out, Starting, Code, In };
    Step                  m_step{Step::Out};
    Label                *m_title, *m_text, *m_code, *m_note;
    Button               *m_main, *m_close;
    wxTimer               m_timer;
    std::shared_ptr<Work>   m_work;
    std::shared_ptr<Answer> m_out;
    SignIn                  m_link;
};

void show_account(wxWindow *parent)
{
    AccountDialog d(parent ? parent : (wxWindow *) wxGetApp().mainframe);
    d.ShowModal();
}

class PrintRow : public wxPanel
{
public:
    PrintRow(wxWindow *parent) : wxPanel(parent), m_timer(this)
    {
        SetBackgroundColour(*wxWHITE);
        auto *s = new wxBoxSizer(wxHORIZONTAL);
        m_who  = new Label(this, Label::Body_13, wxEmptyString);
        m_link = new Label(this, Label::Body_13, wxEmptyString);
        m_link->SetForegroundColour(StateColor::darkModeColorFor(ThemeColor::BrandText));
        m_link->SetCursor(wxCURSOR_HAND);
        s->Add(m_who, 0, wxALIGN_CENTER_VERTICAL);
        s->Add(m_link, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(10));
        SetSizer(s);
        m_link->Bind(wxEVT_LEFT_DOWN, [this](auto &) { m_timer.Stop(); show_account(wxGetTopLevelParent(this)); show(); });
        Bind(wxEVT_TIMER, [this](auto &) {
            bool reached;
            if (m_ask && m_ask->get(reached)) { m_timer.Stop(); m_ask.reset(); show(!reached); }
        });
        show();
    }
    void show(bool no_answer = false)
    {
        const Person p = Account::get().person();
        m_who->SetLabel(p.ok() ? "ATLAS: printing as " + u8(p.name) + (no_answer ? " (ATLAS does not answer now)" : "") : wxString("ATLAS: nobody is signed in"));
        m_link->SetLabel(p.ok() ? "Not you?" : "Sign in");
        fit_text(m_who); fit_text(m_link);
        Fit();
        if (GetParent()) GetParent()->Layout();
    }
    void ask()
    {
        show();
        if (!Account::get().person().ok()) return;
        m_ask = std::make_shared<Answer>();
        in_background([a = m_ask] { a->set(Account::get().check() != Account::Check::NoAnswer); }, [a = m_ask] { a->set(false); });
        m_timer.Start(200);
    }

private:
    Label                  *m_who, *m_link;
    wxTimer                 m_timer;
    std::shared_ptr<Answer> m_ask;
};

wxWindow *print_row(wxWindow *parent) { return new PrintRow(parent); }
void      refresh_row(wxWindow *row) { if (auto *r = dynamic_cast<PrintRow *>(row)) r->ask(); }

}} // namespace
