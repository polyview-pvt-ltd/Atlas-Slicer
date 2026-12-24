#include "AtlasTicket.hpp"
#include "AtlasAccount.hpp"

#include <algorithm>
#include <atomic>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <thread>

#include "libslic3r/Utils.hpp"
#include "libslic3r/libslic3r.h"

namespace fs = boost::filesystem;
using json = nlohmann::json;

namespace Slic3r { namespace Atlas {

// The waiting tickets, one file each. The state is never destroyed: a thread may still run while the program closes.
struct Outbox
{
    std::mutex              lock;    // guards the files and the fields here
    std::condition_variable wake;
    bool                    running{false}, news{false};
};
static Outbox &outbox() { static Outbox *o = new Outbox; return *o; }
static const size_t MOST_WAITING = 200;
static const long long KEEP_MS = 30ll * 86400 * 1000;

static fs::path folder() { return fs::path(data_dir()) / "atlas_outbox"; }
static fs::path file_of(const std::string &id) { return folder() / (id + ".json"); }
static long long now_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }

static json read(const fs::path &p)
{
    boost::nowide::ifstream f(p.string());
    json j = json::parse(std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()), nullptr, false);
    return j.is_object() && j.contains("body") && j["body"].is_object() ? j : json();
}

static void write(const std::string &id, const json &j) // whole or not at all
{
    fs::create_directories(folder());
    const fs::path tmp = folder() / (id + ".new");
    { boost::nowide::ofstream f(tmp.string()); f << j.dump(-1, ' ', false, json::error_handler_t::replace); if (!f) throw std::runtime_error("write"); }
    fs::rename(tmp, file_of(id));
}

static std::string text(const json &j, const char *key)
{
    const auto i = j.find(key);
    return i != j.end() && i->is_string() ? i->get<std::string>() : std::string();
}

// Changes one waiting ticket; quietly nothing when it is gone or can't be written.
template<class F> static void change(const std::string &id, F how)
{
    auto &o = outbox();
    try {
        std::lock_guard<std::mutex> l(o.lock);
        json j = read(file_of(id));
        if (j.is_null()) return;
        how(j);
        write(id, j);
        o.news = true;
    } catch (const std::exception &) {
        BOOST_LOG_TRIVIAL(warning) << "ATLAS: a ticket could not be written";
    }
    o.wake.notify_all();
}

// Sends what can be sent now. False: something is left for later.
static bool send_all()
{
    auto &o = outbox();
    std::vector<fs::path> files;
    {
        std::lock_guard<std::mutex> l(o.lock);
        o.news = false;
        boost::system::error_code ec;
        for (fs::directory_iterator i(folder(), ec), end; !ec && i != end; i.increment(ec))
            if (i->path().extension() == ".json") files.push_back(i->path());
    }
    bool all = true;
    for (const fs::path &p : files) {
        json j;
        { std::lock_guard<std::mutex> l(o.lock); j = read(p); }
        boost::system::error_code ec;
        const std::string id = p.stem().string();
        if (j.is_null() || now_ms() - j.value("made", 0ll) > KEEP_MS) {
            std::lock_guard<std::mutex> l(o.lock);
            fs::remove(p, ec); // broken, or a month old
            continue;
        }
        const std::string state = text(j["body"], "state");
        if (!j.value("ready", false) || text(j, "told") == state) continue; // nothing new to tell: change() wakes this up
        json body    = j["body"];
        body["made"] = j.value("made", 0ll);
        body["now"]  = now_ms();
        const long status = Account::get().put_ticket(text(j, "user"), text(j, "address"), id, body.dump(-1, ' ', false, json::error_handler_t::replace));
        if (status == 200 || status == 400 || status == 413) { // heard; or no use sending it again (409: ATLAS was busy, later)
            if (status != 200) BOOST_LOG_TRIVIAL(warning) << "ATLAS: a ticket was refused: " << status;
            std::lock_guard<std::mutex> l(o.lock);
            json k = read(p); // it may have changed while it was on its way
            if (status != 200 || k.is_null() || (state != "sending" && text(k["body"], "state") == state)) fs::remove(p, ec);
            else try { k["told"] = state; write(id, k); if (text(k["body"], "state") != state) o.news = true; } catch (const std::exception &) {}
        } else
            all = false; // no answer, or another person is signed in: it waits
    }
    return all;
}

static void run()
{
    auto &o = outbox();
    for (;;) {
        bool all = false;
        try { all = send_all(); } catch (...) { BOOST_LOG_TRIVIAL(warning) << "ATLAS: the waiting tickets could not be read"; }
        std::unique_lock<std::mutex> l(o.lock);
        const auto news = [&o] { return o.news; };
        if (all) o.wake.wait(l, news);
        else o.wake.wait_for(l, std::chrono::seconds(60), news);
    }
}

static void ensure_running()
{
    auto &o = outbox();
    std::lock_guard<std::mutex> l(o.lock);
    if (o.running) return;
    o.running = true;
    try { std::thread(run).detach(); } catch (...) { o.running = false; }
}

void start()
{
    try {
        {   // A ticket that was being made when the program last ended: send it as it is; how the sending went is not known.
            // Younger ones may belong to another Studio window that is open now.
            std::lock_guard<std::mutex> l(outbox().lock);
            if (!fs::exists(folder())) return;
            for (fs::directory_iterator i(folder()), end; i != end; ++i) {
                if (i->path().extension() != ".json") continue;
                json j = read(i->path());
                if (j.is_null() || now_ms() - j.value("made", 0ll) < 10 * 60 * 1000) continue;
                if (!j.value("ready", false)) { j["ready"] = true; write(i->path().stem().string(), j); }
            }
        }
        ensure_running();
    } catch (const std::exception &) {
        BOOST_LOG_TRIVIAL(warning) << "ATLAS: the waiting tickets could not be read";
    }
}

// SHA-256 of the file's exact bytes, 64 hex digits; empty when it can't be read. ATLAS knows a file of a print set by it.
static std::string hash_of(const std::string &file)
{
    boost::nowide::ifstream f(file, std::ios::binary);
    std::unique_ptr<EVP_MD_CTX, void (*)(EVP_MD_CTX *)> c(EVP_MD_CTX_new(), [](EVP_MD_CTX *p) { EVP_MD_CTX_free(p); });
    if (!f || !c || EVP_DigestInit_ex(c.get(), EVP_sha256(), nullptr) != 1) return {};
    std::vector<char> buf(1 << 20);
    while (f) {
        f.read(buf.data(), buf.size());
        if (f.gcount() > 0 && EVP_DigestUpdate(c.get(), buf.data(), (size_t) f.gcount()) != 1) return {};
    }
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int  n = 0;
    if (!f.eof() || EVP_DigestFinal_ex(c.get(), md, &n) != 1) return {};
    static const char *digits = "0123456789abcdef";
    std::string hex;
    for (unsigned int i = 0; i < n; ++i) { hex += digits[md[i] >> 4]; hex += digits[md[i] & 15]; }
    return hex;
}

static json body_of(const Estimate &e)
{
    json fils = json::array();
    for (const Filament &f : e.filaments)
        fils.push_back({{"material", f.material}, {"brand", f.brand}, {"colour", f.colour}, {"preset", f.preset}, {"mg", f.mg}});
    json b{{"secs", e.secs}, {"layers", e.layers}, {"fils", fils}};
    if (!e.at.empty()) b["curve"] = {{"at", e.at}, {"mg", e.mg}, {"secs", e.at_secs}};
    return b;
}

Ticket::Ticket(const Job &job)
{
    try {
        const Person who = Account::get().person();
        if (!who.ok()) return; // nobody is signed in to ATLAS: it will say "not known"
        unsigned char b[16];
        if (RAND_bytes(b, sizeof(b)) != 1) return;
        static const char *digits = "0123456789abcdef";
        std::string id;
        for (unsigned char c : b) { id += digits[c >> 4]; id += digits[c & 15]; }
        // Only what is named here goes to ATLAS: never the printer's access code or anything of the Bambu account.
        const json j{{"user", who.id}, {"address", Account::get().token_address()}, {"made", now_ms()}, {"ready", false},
            {"body", {{"state", "sending"}, {"serial", job.serial}, {"job", job.name}, {"plate", job.plate}, {"way", job.way},
                      {"version", std::string(SLIC3R_VERSION) + ", plug-in " + job.plugin}}}};
        {
            std::lock_guard<std::mutex> l(outbox().lock);
            boost::system::error_code ec;
            if ((size_t) std::distance(fs::directory_iterator(folder(), ec), fs::directory_iterator()) >= MOST_WAITING) return;
            write(id, j);
        }
        m_id = id;
        ensure_running();
        // The file is read on a thread of its own: the print does not wait for it.
        std::thread([id, file = job.file, plate = job.plate, known = job.known] {
            json found = json::object();
            try {
                Estimate e = known;
                if ((!file.empty() && read_sliced(file, plate, e)) || e.secs > 0) found = body_of(e);
            } catch (...) {
                BOOST_LOG_TRIVIAL(warning) << "ATLAS: the sliced file could not be read";
            }
            try {
                const std::string hash = file.empty() ? std::string() : hash_of(file);
                if (!hash.empty()) found["fileHash"] = hash;
            } catch (...) {}
            change(id, [&found](json &j) { j["body"].update(found); j["ready"] = true; });
        }).detach();
    } catch (...) {
        BOOST_LOG_TRIVIAL(warning) << "ATLAS: no ticket could be made for this print";
    }
}

void Ticket::heard(const std::string &job_info)
{
    const json j = json::parse(job_info, nullptr, false);
    if (!j.is_object()) return;
    for (const char *key : {"task_id", "job_id"}) {
        const auto i = j.find(key);
        if (i == j.end()) continue;
        const std::string n = i->is_string() ? i->get<std::string>() : i->is_number_integer() ? i->dump() : std::string();
        if (!n.empty() && n != "0") { m_number = n; return; }
    }
}

void Ticket::done(bool sent, bool unsure)
{
    if (m_done) return;
    m_done = true;
    if (!m_id.empty()) change(m_id, [this, sent, unsure](json &j) { j["body"]["state"] = unsure ? "unsure" : sent ? "sent" : "failed"; j["body"]["jobNo"] = m_number; });
}

Ticket::~Ticket() { try { done(false); } catch (...) {} }

}} // namespace
