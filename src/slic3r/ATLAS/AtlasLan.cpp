// How a Bambu printer takes a file and a start command over the network was learned from published open source, both
// under the AGPL as this program is: ClusterM/open-bamboo-networking and cyrinux/bambu-lan-plugin-aarch64. Nothing that
// signs commands or belongs to Bambu's keys is used here.
#include "AtlasLan.hpp"

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>
#include <chrono>
#include <condition_variable>
#include <curl/curl.h>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <thread>

#include "libslic3r/Utils.hpp"
#include "slic3r/Utils/FileTransferUtils.hpp"
#include "slic3r/Utils/Http.hpp"

using json  = nlohmann::json;
using Clock = std::chrono::steady_clock;

namespace Slic3r { namespace Atlas {

namespace {

const char *NO_ANSWER = "The printer does not answer. Check that it is switched on and that this computer is in the office network.";

LanAnswer fail(const std::string &text) { return {Lan::Failed, text}; }
bool      stopped(const LanCancel &c) { return c && c(); }
void      nap(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

std::string text(const json &j, const char *key)
{
    auto i = j.find(key);
    return i != j.end() && i->is_string() ? i->get<std::string>() : std::string();
}

long long number(const json &j, const char *key)
{
    auto i = j.find(key);
    return i != j.end() && i->is_number_integer() ? i->get<long long>() : 0;
}

// ---- the printer must prove that it is this printer before it gets the access code: its certificate comes from Bambu
// and names its serial number.
struct Proof
{
    std::string serial;
    std::string pem;
    bool        other{false}; // something else answered
};

int check_printer(X509_STORE_CTX *store, void *arg)
{
    auto *p  = static_cast<Proof *>(arg);
    bool  ok = X509_verify_cert(store) == 1;
    if (ok) {
        X509 *cert = X509_STORE_CTX_get0_cert(store);
        char  cn[128] = {0};
        const int n = cert ? X509_NAME_get_text_by_NID(X509_get_subject_name(cert), NID_commonName, cn, sizeof(cn)) : -1;
        ok = n > 0 && std::string(cn, n) == p->serial;
        if (!ok) X509_STORE_CTX_set_error(store, X509_V_ERR_APPLICATION_VERIFICATION);
    }
    if (!ok) p->other = true;
    return ok ? 1 : 0;
}

CURLcode trust_bambu_only(CURL *, void *ctx, void *arg)
{
    auto *p     = static_cast<Proof *>(arg);
    auto *store = X509_STORE_new();
    BIO  *bio   = BIO_new_mem_buf(p->pem.data(), (int) p->pem.size());
    int   n     = 0;
    while (X509 *x = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr)) {
        if (X509_STORE_add_cert(store, x) == 1) ++n;
        X509_free(x);
    }
    ERR_clear_error(); // the end of the list is an "error" for OpenSSL
    BIO_free(bio);
    SSL_CTX_set_cert_store(static_cast<SSL_CTX *>(ctx), store); // takes the store
    SSL_CTX_set_verify(static_cast<SSL_CTX *>(ctx), SSL_VERIFY_PEER, nullptr);
    SSL_CTX_set_cert_verify_callback(static_cast<SSL_CTX *>(ctx), check_printer, p);
    return n ? CURLE_OK : CURLE_SSL_CERTPROBLEM;
}

using Curl = std::unique_ptr<CURL, decltype(&curl_easy_cleanup)>;

Curl open_curl(const std::string &url, Proof &proof)
{
    Http::tls_global_init();
    Curl c(curl_easy_init(), &curl_easy_cleanup);
    if (!c) return c;
    if (proof.pem.empty()) {
        boost::nowide::ifstream f(resources_dir() + "/cert/printer.cer", std::ios::binary);
        proof.pem.assign(std::istreambuf_iterator<char>(f), {});
    }
    curl_easy_setopt(c.get(), CURLOPT_URL, url.c_str());
    curl_easy_setopt(c.get(), CURLOPT_PROXY, "");
    curl_easy_setopt(c.get(), CURLOPT_CAINFO, nullptr);
    curl_easy_setopt(c.get(), CURLOPT_CAPATH, nullptr);
    curl_easy_setopt(c.get(), CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c.get(), CURLOPT_SSL_VERIFYHOST, 0L); // the certificate names the serial, not the address: check_printer
    curl_easy_setopt(c.get(), CURLOPT_SSL_CTX_FUNCTION, trust_bambu_only);
    curl_easy_setopt(c.get(), CURLOPT_SSL_CTX_DATA, &proof);
    curl_easy_setopt(c.get(), CURLOPT_SSLVERSION, (long) (CURL_SSLVERSION_TLSv1_2 | CURL_SSLVERSION_MAX_TLSv1_2));
    curl_easy_setopt(c.get(), CURLOPT_SSL_ENABLE_ALPN, 0L);
    curl_easy_setopt(c.get(), CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(c.get(), CURLOPT_NOSIGNAL, 1L);
    return c;
}

LanAnswer no_link(const Proof &proof, CURLcode e)
{
    BOOST_LOG_TRIVIAL(warning) << "ATLAS lan: no link: " << curl_easy_strerror(e);
    if (proof.other) return fail("Another device answers at this address, not this printer. Check the printer's IP address.");
    return fail(NO_ANSWER);
}

// ---- the printer's message service (MQTT 3.1.1), only what is needed here
class Link
{
public:
    explicit Link(const LanJob &job) : m_job(job) { m_proof.serial = job.serial; }

    LanAnswer open()
    {
        m_curl = open_curl("https://" + m_job.ip + ":" + std::to_string(m_job.port_mqtt), m_proof);
        if (!m_curl) return fail(NO_ANSWER);
        curl_easy_setopt(m_curl.get(), CURLOPT_CONNECT_ONLY, 1L);
        const CURLcode e = curl_easy_perform(m_curl.get());
        if (e != CURLE_OK) return no_link(m_proof, e);
        unsigned char r[6] = {0};
        RAND_bytes(r, sizeof(r));
        std::string id = "atlas-studio-";
        for (unsigned char b : r) { id += "0123456789abcdef"[b >> 4]; id += "0123456789abcdef"[b & 15]; }
        const std::string head = str("MQTT") + std::string("\x04\xC2\x00\x3C", 4);
        if (!send(0x10, head + str(id) + str("bblp") + str(m_job.code))) return fail(NO_ANSWER);
        int kind = 0;
        std::string body;
        if (!wait(kind, body, 10000) || kind >> 4 != 2 || body.size() < 2) return fail(NO_ANSWER);
        if (body[1] == 4 || body[1] == 5) return {Lan::WrongCode, "The printer did not accept the access code."};
        if (body[1] != 0) return fail("The printer refused the connection.");
        if (!send(0x82, std::string("\x00\x01", 2) + str("device/" + m_job.serial + "/report") + std::string(1, '\0'))) return fail(NO_ANSWER);
        if (!publish(R"({"pushing":{"sequence_id":"0","command":"pushall"}})")) return fail(NO_ANSWER);
        return {Lan::Ok, {}};
    }

    bool publish(const std::string &payload) { return send(0x30, str("device/" + m_job.serial + "/request") + payload); }

    // The next "print" message. false: nothing within the time, or the link is gone (then lost() is true)
    bool next(json &print, int ms)
    {
        const auto until = Clock::now() + std::chrono::milliseconds(ms);
        while (!m_lost) {
            const int left = (int) std::chrono::duration_cast<std::chrono::milliseconds>(until - Clock::now()).count();
            int         kind = 0;
            std::string body;
            if (left <= 0 || !wait(kind, body, left)) return false;
            if (kind >> 4 != 3 || body.size() < 2) continue;
            const size_t n = ((unsigned char) body[0] << 8 | (unsigned char) body[1]) + 2 + (kind & 6 ? 2 : 0);
            if (body.size() < n) continue;
            json j = json::parse(body.begin() + n, body.end(), nullptr, false);
            if (!j.is_object()) continue;
            auto p = j.find("print");
            if (p == j.end() || !p->is_object()) continue;
            print = *p;
            return true;
        }
        return false;
    }

    bool lost() const { return m_lost; }

private:
    static std::string str(const std::string &s) { return std::string{char(s.size() >> 8), char(s.size() & 255)} + s; }

    bool send(int kind, const std::string &body)
    {
        std::string out(1, char(kind));
        size_t      n = body.size();
        do { out += char(n % 128 | (n > 127 ? 128 : 0)); n /= 128; } while (n);
        out += body;
        const auto until = Clock::now() + std::chrono::seconds(10);
        for (size_t done = 0; done < out.size();) {
            size_t         k = 0;
            const CURLcode e = curl_easy_send(m_curl.get(), out.data() + done, out.size() - done, &k);
            if (e == CURLE_AGAIN && Clock::now() < until) { nap(20); continue; }
            if (e != CURLE_OK) { m_lost = true; return false; }
            done += k;
        }
        return true;
    }

    bool wait(int &kind, std::string &body, int ms)
    {
        const auto until = Clock::now() + std::chrono::milliseconds(ms);
        while (!m_lost) {
            // a whole packet in what came so far?
            size_t len = 0, at = 1, mul = 1;
            bool   whole = false;
            while (at < m_in.size() && at < 5) {
                const unsigned char b = m_in[at++];
                len += (b & 127) * mul; mul *= 128;
                if (!(b & 128)) { whole = true; break; }
            }
            if ((!whole && at >= 5) || len > 4 * 1024 * 1024) { m_lost = true; return false; }
            if (whole && m_in.size() >= at + len) {
                kind = (unsigned char) m_in[0];
                body = m_in.substr(at, len);
                m_in.erase(0, at + len);
                return true;
            }
            char           buf[16384];
            size_t         k = 0;
            const CURLcode e = curl_easy_recv(m_curl.get(), buf, sizeof(buf), &k);
            if (e == CURLE_OK && k) { m_in.append(buf, k); continue; }
            if (e != CURLE_AGAIN) { m_lost = true; return false; }
            if (Clock::now() >= until) return false;
            nap(20);
        }
        return false;
    }

    LanJob      m_job;
    Proof       m_proof;
    Curl        m_curl{nullptr, &curl_easy_cleanup};
    std::string m_in;
    bool        m_lost{false};
};

struct State { std::string state, name; long long error{0}; };

// Opens the link and reads the printer's whole status: it must be open for commands without a signature, and free.
LanAnswer open_free(Link &link, State &was, const LanCancel &cancel)
{
    LanAnswer a = link.open();
    if (a.how != Lan::Ok) return a;
    std::string fun;
    const auto  until = Clock::now() + std::chrono::seconds(12);
    while (Clock::now() < until && !link.lost() && (was.state.empty() || fun.empty())) {
        if (stopped(cancel)) return {Lan::Canceled, {}};
        json p;
        if (!link.next(p, 500)) continue;
        if (!text(p, "gcode_state").empty()) was.state = text(p, "gcode_state");
        if (!text(p, "fun").empty()) fun = text(p, "fun");
        if (p.contains("print_error")) was.error = number(p, "print_error");
        if (p.contains("subtask_name")) was.name = text(p, "subtask_name");
    }
    if (was.state.empty() || fun.empty()) return fail("The printer did not say how it is. Nothing was sent. Try again.");
    char *end = nullptr;
    const unsigned long long bits = std::strtoull(fun.c_str(), &end, 16);
    if (*end || bits >> 29 & 1)
        return fail("Developer Mode is off on this printer, so it does not take a print from ATLAS Studio. Switch it on at the printer: Settings, LAN Only, Developer Mode.");
    if (was.state != "IDLE" && was.state != "FINISH" && was.state != "FAILED")
        return fail("The printer is busy. Nothing was sent.");
    return {Lan::Ok, {}};
}

// ---- the file: to the USB stick over FTPS
struct Going { const LanProgress *progress; const LanCancel *cancel; int last{-1}; };

int on_going(void *arg, curl_off_t, curl_off_t, curl_off_t total, curl_off_t now)
{
    auto *g = static_cast<Going *>(arg);
    if (stopped(*g->cancel)) return 1;
    const int percent = total > 0 ? int(now * 100 / total) : 0;
    if (percent != g->last && *g->progress) (*g->progress)(1, g->last = percent);
    return 0;
}

size_t read_file(char *to, size_t size, size_t n, void *arg)
{
    auto *f = static_cast<boost::nowide::ifstream *>(arg);
    f->read(to, size * n);
    return f->bad() ? CURL_READFUNC_ABORT : (size_t) f->gcount();
}

LanAnswer to_stick(const LanJob &job, const std::string &remote, const LanProgress &progress, const LanCancel &cancel)
{
    boost::nowide::ifstream   f(job.file, std::ios::binary);
    boost::system::error_code ec;
    const auto                size = boost::filesystem::file_size(job.file, ec);
    if (!f || ec || !size) return fail("The sliced file could not be read. Slice again.");
    Proof proof;
    proof.serial = job.serial;
    Curl c = open_curl("ftps://" + job.ip + ":" + std::to_string(job.port_ftp) + "/" + remote, proof); // remote has only plain characters
    if (!c) return fail(NO_ANSWER);
    Going going{&progress, &cancel};
    curl_easy_setopt(c.get(), CURLOPT_USERNAME, "bblp");
    curl_easy_setopt(c.get(), CURLOPT_PASSWORD, job.code.c_str());
    curl_easy_setopt(c.get(), CURLOPT_USE_SSL, (long) CURLUSESSL_ALL);
    curl_easy_setopt(c.get(), CURLOPT_FTP_USE_EPSV, 0L);
    curl_easy_setopt(c.get(), CURLOPT_FTP_SKIP_PASV_IP, 1L);
    curl_easy_setopt(c.get(), CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(c.get(), CURLOPT_READFUNCTION, read_file);
    curl_easy_setopt(c.get(), CURLOPT_READDATA, &f);
    curl_easy_setopt(c.get(), CURLOPT_INFILESIZE_LARGE, (curl_off_t) size);
    curl_easy_setopt(c.get(), CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c.get(), CURLOPT_XFERINFOFUNCTION, on_going);
    curl_easy_setopt(c.get(), CURLOPT_XFERINFODATA, &going);
    curl_easy_setopt(c.get(), CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(c.get(), CURLOPT_LOW_SPEED_TIME, 60L);
    const CURLcode e = curl_easy_perform(c.get());
    if (e == CURLE_OK) return {Lan::Ok, {}};
    if (e == CURLE_ABORTED_BY_CALLBACK) return {Lan::Canceled, {}};
    if (e == CURLE_LOGIN_DENIED) return {Lan::WrongCode, "The printer did not accept the access code."};
    if (e == CURLE_COULDNT_CONNECT || proof.other) return no_link(proof, e);
    BOOST_LOG_TRIVIAL(warning) << "ATLAS lan: upload: " << curl_easy_strerror(e);
    return fail("The file did not get onto the USB stick in the printer. Check the stick and its free space. Nothing was started.");
}

// ---- the file: to the printer's internal storage, as Studio's own "Send to Printer" does it
LanAnswer to_internal(const LanJob &job, const std::string &remote, const LanProgress &progress, const LanCancel &cancel)
{
    struct Shared { std::mutex m; bool done{false}; int res{0}, code{0}, percent{0}; };
    auto s = std::make_shared<Shared>();
    try {
        auto tunnel = std::make_shared<FileTransferTunnel>(module(), "bambu:///local/" + job.ip + "?port=6000&user=bblp&passwd=" + job.code);
        if (!tunnel->check_valid() || !tunnel->sync_start_connect()) return fail("The printer's internal storage does not answer. Nothing was started. You can also put a USB stick in the printer and try again.");
        const json what = {{"cmd_type", 5}, {"dest_storage", "emmc"}, {"dest_name", remote}, {"file_path", job.file}};
        auto       up   = std::make_shared<FileTransferJob>(module(), what.dump());
        if (!up->check_valid()) return fail("The file could not be sent to the printer. Nothing was started.");
        up->on_result([s](int res, int code, std::string, std::vector<std::byte>) {
            std::lock_guard<std::mutex> l(s->m);
            s->res = res; s->code = code; s->done = true;
        });
        up->on_msg([s](int kind, std::string t) {
            if (kind != 0) return;
            const json j = json::parse(t, nullptr, false);
            if (!j.is_object()) return;
            std::lock_guard<std::mutex> l(s->m);
            s->percent = (int) std::max(0LL, std::min(100LL, number(j, "progress")));
        });
        up->start_on(*tunnel);
        int  last = -1;
        auto moved = Clock::now();
        for (;;) {
            bool done; int res, code, percent;
            { std::lock_guard<std::mutex> l(s->m); done = s->done; res = s->res; code = s->code; percent = s->percent; }
            if (done) {
                nap(200); // the plug-in is still on its way out of the call that told us
                if (res == 0) return {Lan::Ok, {}};
                BOOST_LOG_TRIVIAL(warning) << "ATLAS lan: internal storage: " << res << " " << code;
                return fail("The printer did not take the file into its internal storage (code " + std::to_string(res) + "/" + std::to_string(code) + "). Nothing was started.");
            }
            if (percent != last) { last = percent; moved = Clock::now(); if (progress) progress(1, percent); }
            const bool late = Clock::now() - moved > std::chrono::seconds(120);
            if (late || stopped(cancel)) {
                up->cancel();
                for (int i = 0; i < 50 && !done; ++i) { nap(100); std::lock_guard<std::mutex> l(s->m); done = s->done; }
                if (!done) { new auto(up); new auto(tunnel); } // the plug-in may still call back: never free them under it
                return late ? fail("Sending the file stopped halfway. Nothing was started. Try again.") : LanAnswer{Lan::Canceled, {}};
            }
            nap(100);
        }
    } catch (const std::exception &) {
        return fail("Bambu's network plug-in is not ready. Nothing was started.");
    }
}

json list(const std::string &s)
{
    json j = json::parse(s, nullptr, false);
    return j.is_array() ? j : json::array();
}

} // namespace

bool lan_direct(const std::string &serial)
{
    return serial.compare(0, 3, "093") == 0; // H2S. Other models are added when a real one has been tried.
}

std::string lan_file_name(const std::string &name, const std::string &from)
{
    std::string s, who;
    for (char c : from)
        if (who.size() < 8 && ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) who += c;
    for (unsigned char c : name) {
        const bool plain = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_' || c == '.';
        if (plain) s += char(c);
        else if (!s.empty() && s.back() != '_') s += '_';
    }
    for (const char *end : {".3mf", ".gcode"}) {
        const size_t n = std::string(end).size();
        if (s.size() >= n && s.compare(s.size() - n, n, end) == 0) s.resize(s.size() - n);
    }
    s.erase(0, s.find_first_not_of("._-"));
    if (s.size() > 80) s.resize(80);
    return (s.empty() ? "atlas_print" : s) + (who.empty() ? "" : "-" + who) + ".gcode.3mf";
}

std::string lan_command(const LanJob &job, const std::string &remote, const std::string &url, const std::string &number)
{
    json p = {{"sequence_id", number}, {"command", "project_file"},
              {"param", "Metadata/plate_" + std::to_string(std::max(1, job.plate)) + ".gcode"},
              {"project_id", "0"}, {"profile_id", "0"}, {"task_id", "0"}, {"subtask_id", "0"},
              {"subtask_name", job.name}, {"file", remote}, {"url", url}, {"md5", "from_sd_card"},
              {"bed_type", job.bed.empty() ? "auto" : job.bed}, {"bed_leveling", job.level}, {"flow_cali", job.flow},
              {"vibration_cali", job.vibration}, {"layer_inspect", job.inspect}, {"timelapse", job.timelapse},
              {"use_ams", job.use_ams}, {"ams_mapping", list(job.ams)}, {"ams_mapping2", list(job.ams2)},
              {"auto_bed_leveling", job.auto_level}, {"nozzle_offset_cali", job.auto_offset}, {"extrude_cali_flag", job.auto_flow},
              {"cfg", std::to_string((job.change_assist ? 1 : 0) | (job.timelapse_internal ? 4 : 0))}};
    if (!list(job.nozzles).empty()) p["nozzle_mapping"] = list(job.nozzles);
    if (job.manual_cali >= 0) p["extrude_cali_manual_mode"] = job.manual_cali;
    return json{{"print", p}}.dump(-1, ' ', false, json::error_handler_t::replace);
}

LanAnswer lan_check(const LanJob &job, const LanCancel &cancel)
{
    Link  link(job);
    State was;
    return open_free(link, was, cancel);
}

LanAnswer lan_print(const LanJob &job, const LanProgress &progress, const LanCancel &cancel)
{
    if (job.use_ams && (list(job.ams).empty() || list(job.ams2).empty()))
        return fail("The filament slots are not known. Choose them again in the Print window. Nothing was sent.");
    { // before the long upload: is it worth it?
        const LanAnswer a = lan_check(job, cancel);
        if (a.how != Lan::Ok) return a;
    }
    const std::string remote = lan_file_name(job.name, job.from);
    if (progress) progress(1, 0);
    if (!job.internal && !job.stick) return fail("Put a USB stick in the printer first. Nothing was sent.");
    LanAnswer a = job.internal ? to_internal(job, remote, progress, cancel) : to_stick(job, remote, progress, cancel);
    if (a.how != Lan::Ok) return a;

    Link  link(job); // a new link: the upload can take longer than the printer keeps a silent one
    State was;
    a = open_free(link, was, cancel);
    if (a.how != Lan::Ok) return a;
    if (stopped(cancel)) return {Lan::Canceled, {}};
    if (progress) progress(3, 0);
    unsigned int r = 0;
    RAND_bytes(reinterpret_cast<unsigned char *>(&r), sizeof(r));
    const std::string number_ = std::to_string(100000 + r % 900000);
    const std::string unsure  = "The start command was sent, but the printer did not confirm it. Look at the printer before you send this print again.";
    if (!link.publish(lan_command(job, remote, job.internal ? "brtc://emmc/" + remote : "ftp:///" + remote, number_))) return {Lan::Unsure, unsure};
    BOOST_LOG_TRIVIAL(info) << "ATLAS lan: start command " << number_ << " sent, internal storage " << job.internal;

    // From here on nothing is sent again, and Cancel only stops the waiting: the printer has the command.
    bool       accepted = false;
    auto       until = Clock::now() + std::chrono::seconds(30);
    while (Clock::now() < until && !link.lost() && !stopped(cancel)) {
        json p;
        if (!link.next(p, 500)) continue;
        if (text(p, "command") == "project_file") {
            if (text(p, "sequence_id") != number_) continue;
            std::string how = text(p, "result");
            for (char &c : how) c = (char) std::tolower((unsigned char) c);
            if (how.compare(0, 4, "fail") == 0) {
                const std::string why = text(p, "reason");
                return fail("The printer refused the print" + (why.empty() ? std::string(".") : ": " + why.substr(0, 200)));
            }
            if (!accepted) until = Clock::now() + std::chrono::seconds(20);
            accepted = true;
            continue;
        }
        const std::string state = text(p, "gcode_state");
        const long long   error = p.contains("print_error") ? number(p, "print_error") : was.error;
        if (error && error != was.error) {
            char hex[32];
            std::snprintf(hex, sizeof(hex), "%04X-%04X", unsigned(error >> 16 & 0xFFFF), unsigned(error & 0xFFFF));
            return {Lan::Unsure, std::string(accepted ? "The printer took the print and reports error " : "The printer reports error ") + hex + ". Look at its screen before you send this print again."};
        }
        was.error = error;
        if (p.contains("subtask_name") && text(p, "subtask_name") != job.name) continue; // somebody else's print
        if (state == "PREPARE" || state == "RUNNING" || state == "SLICING") return {Lan::Ok, {}};
    }
    return accepted ? LanAnswer{Lan::Ok, {}} : LanAnswer{Lan::Unsure, unsure};
}

}} // namespace
