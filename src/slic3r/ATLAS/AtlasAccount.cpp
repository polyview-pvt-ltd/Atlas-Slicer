#include "AtlasAccount.hpp"

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <dpapi.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/libslic3r.h"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/Utils/Http.hpp"

namespace fs = boost::filesystem;
using json = nlohmann::json;

namespace Slic3r { namespace Atlas {

static const char *DEFAULT_ADDRESS = "https://atlas.polyview.in";

static std::string hex(const unsigned char *p, size_t n)
{
    static const char *digits = "0123456789abcdef";
    std::string        s;
    for (size_t i = 0; i < n; ++i) { s += digits[p[i] >> 4]; s += digits[p[i] & 15]; }
    return s;
}

static std::string unhex(const std::string &s)
{
    std::string out;
    if (s.size() % 2) return out;
    for (size_t i = 0; i < s.size(); i += 2) {
        auto v = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
        const int a = v(s[i]), b = v(s[i + 1]);
        if (a < 0 || b < 0) return {};
        out += char(a * 16 + b);
    }
    return out;
}

static std::string sha256(const std::string &s)
{
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int  n = 0;
    if (EVP_Digest(s.data(), s.size(), md, &n, EVP_sha256(), nullptr) != 1) return {};
    return hex(md, n);
}

static size_t write_body(char *data, size_t size, size_t n, void *to)
{
    auto *body = static_cast<std::string *>(to);
    if (body->size() + size * n > 1024 * 1024) return 0; // ATLAS never sends that much here
    body->append(data, size * n);
    return size * n;
}

// One request to ATLAS. Studio's own Http class is not used: it adds the Bambu client details to every request and
// follows redirects. Here: https only, the certificate is always checked, no redirect is followed, nothing is logged.
static Reply request(const char *method, const std::string &url, const std::string &body, const std::string &token = {})
{
    Reply r;
    if (url.compare(0, 8, "https://") != 0) return r;
    Http::tls_global_init();
    CURL *c = curl_easy_init();
    if (!c) return r;
    curl_slist *head = curl_slist_append(nullptr, "Content-Type: application/json");
    if (!token.empty()) head = curl_slist_append(head, ("Authorization: Bearer " + token).c_str());
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "https");
#else
    curl_easy_setopt(c, CURLOPT_PROTOCOLS, CURLPROTO_HTTPS);
#endif
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(c, CURLOPT_SSL_OPTIONS, (long) CURLSSLOPT_NATIVE_CA);
#ifdef _WIN32
    curl_easy_setopt(c, CURLOPT_SSLVERSION, (long) CURL_SSLVERSION_MAX_TLSv1_2); // as Studio's own Http class does on Windows
#endif
    curl_easy_setopt(c, CURLOPT_IPRESOLVE, (long) CURL_IPRESOLVE_V4);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, SLIC3R_APP_NAME "/" SLIC3R_VERSION);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, head);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, write_body);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &r.body);
    if (std::string(method) != "GET") {
        curl_easy_setopt(c, CURLOPT_POST, 1L);
        curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method);
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long) body.size());
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, body.c_str());
    }
    const CURLcode e = curl_easy_perform(c);
    if (e == CURLE_OK)
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &r.status);
    else
        BOOST_LOG_TRIVIAL(warning) << "ATLAS: no answer: " << curl_easy_strerror(e);
    curl_slist_free_all(head);
    curl_easy_cleanup(c);
    return r;
}

static json parse(const std::string &s)
{
    json j = json::parse(s, nullptr, false);
    return j.is_object() ? j : json::object();
}

static std::string text(const json &j, const char *key)
{
    auto i = j.find(key);
    return i != j.end() && i->is_string() ? i->get<std::string>() : std::string();
}

static Person person_of(const json &j)
{
    auto i = j.find("user");
    return i != j.end() && i->is_object() ? Person{text(*i, "id"), text(*i, "name")} : Person{};
}

// ---- the token on this computer: Windows protects it for this Windows user (DPAPI); elsewhere the file can be read
// by this user only.
static fs::path token_file() { return fs::path(data_dir()) / "atlas_account.json"; }

static std::string protect(const std::string &s)
{
#ifdef _WIN32
    DATA_BLOB in{(DWORD) s.size(), (BYTE *) s.data()}, out{};
    if (!CryptProtectData(&in, L"Atlas Slicer", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return {};
    std::string r = hex(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return r;
#else
    return hex((const unsigned char *) s.data(), s.size());
#endif
}

static std::string unprotect(const std::string &h)
{
    std::string s = unhex(h);
#ifdef _WIN32
    if (s.empty()) return {};
    DATA_BLOB in{(DWORD) s.size(), (BYTE *) s.data()}, out{};
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return {};
    s.assign((char *) out.pbData, out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
#endif
    return s;
}

Account &Account::get()
{
    static Account *a = new Account; // never destroyed: a worker thread may still use it while the program closes
    return *a;
}

std::string Account::address() const
{
    std::string a = GUI::wxGetApp().app_config ? GUI::wxGetApp().app_config->get("atlas_address") : std::string();
    while (!a.empty() && a.back() == '/') a.pop_back();
    return a.compare(0, 8, "https://") == 0 && a.size() > 8 && a.find_first_of(" \"<>\\@?#") == std::string::npos ? a : DEFAULT_ADDRESS;
}

struct Saved
{
    std::string address, token;
    Person      who;
};

static Saved read_file()
{
    Saved s;
    try {
        boost::nowide::ifstream f(token_file().string());
        if (!f) return s;
        const json j = parse(std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()));
        s.address = text(j, "address"); s.token = unprotect(text(j, "token")); s.who = person_of(j);
        if (s.token.empty() || !s.who.ok()) return Saved{};
    } catch (const std::exception &) {
        BOOST_LOG_TRIVIAL(warning) << "ATLAS: the saved sign-in could not be read";
    }
    return s;
}

static void write_file(const std::string &what) // throws
{
    const fs::path p = token_file(), tmp = p.string() + ".new";
    fs::remove(tmp);
#ifdef _WIN32
    boost::nowide::ofstream f(tmp.string());
    f << what;
    f.close();
    if (!f) throw std::runtime_error("write");
#else
    const int fd = ::open(tmp.string().c_str(), O_CREAT | O_EXCL | O_WRONLY, 0600); // closed to others from the first moment
    if (fd < 0) throw std::runtime_error("open");
    const bool ok = ::write(fd, what.data(), what.size()) == (ssize_t) what.size();
    if (::close(fd) != 0 || !ok) throw std::runtime_error("write");
#endif
    fs::rename(tmp, p);
}

void Account::load() // with m_lock held; the first call comes from the main thread
{
    if (m_loaded) return;
    m_loaded = true;
    const Saved s = read_file();
    if (s.token.empty() || s.address != address()) return; // a token belongs to the ATLAS that gave it, never to another
    m_token = s.token; m_token_address = s.address; m_person = s.who;
}

void Account::drop() // with m_lock held
{
    const Saved s = read_file();
    if (!s.token.empty() && s.token != m_token && s.address == m_token_address) { // another window signed somebody in: keep that
        m_token = s.token; m_person = s.who;
        return;
    }
    m_token.clear(); m_person = {};
    boost::system::error_code ec;
    fs::remove(token_file(), ec);
}

Person Account::person()
{
    std::lock_guard<std::mutex> l(m_lock);
    load();
    return m_person;
}

void Account::keep(const std::string &address, const std::string &token, const Person &who)
{
    std::lock_guard<std::mutex> l(m_lock);
    m_loaded = true;
    m_token = token; m_token_address = address; m_person = who;
    try {
        const std::string kept = protect(token);
        if (kept.empty()) throw std::runtime_error("protect");
        write_file(json{{"address", address}, {"token", kept}, {"user", {{"id", who.id}, {"name", who.name}}}}.dump());
    } catch (const std::exception &) { // still signed in until the program is closed
        BOOST_LOG_TRIVIAL(warning) << "ATLAS: the sign-in could not be saved";
    }
}

std::string Account::forget(std::string &address)
{
    std::lock_guard<std::mutex> l(m_lock);
    load();
    std::string t = m_token;
    address = m_token_address;
    drop();
    m_token.clear(); m_person = {}; // signed out in this window, also when another window has somebody else
    return t;
}

bool Account::begin(SignIn &s, const std::string &pc, std::string &error)
{
    unsigned char b[32];
    if (RAND_bytes(b, sizeof(b)) != 1) { error = "This computer could not make a random number."; return false; }
    s.secret  = hex(b, sizeof(b));
    const Reply r = request("POST", s.address + "/api/studio/link",
        json{{"hash", sha256(s.secret)}, {"pc", pc}, {"version", SLIC3R_VERSION}}.dump(-1, ' ', false, json::error_handler_t::replace));
    const json j = parse(r.body);
    s.id = text(j, "id"); s.code = text(j, "code");
    const auto seconds = j.find("seconds");
    s.seconds = seconds != j.end() && seconds->is_number_integer() ? seconds->get<int>() : 0;
    // the number goes into an address that the browser opens: nothing but the letters and digits it is made of
    if (r.status == 200 && !s.id.empty() && s.id.find_first_not_of("0123456789abcdef") == std::string::npos && !s.code.empty()) return true;
    error = r.status == 0 ? "ATLAS can't be reached. Is this computer on the office network?" : text(j, "error");
    if (error.empty()) error = "This ATLAS does not know Atlas Slicer yet.";
    return false;
}

Account::Poll Account::poll(const SignIn &s, std::string &token, Person &who)
{
    const Reply r = request("POST", s.address + "/api/studio/link/poll", json{{"id", s.id}, {"secret", s.secret}}.dump());
    if (r.status == 200) {
        const json j = parse(r.body);
        token = text(j, "token"); who = person_of(j);
        return !token.empty() && who.ok() ? Poll::Done : Poll::Ended;
    }
    return r.status == 410 || r.status == 403 || r.status == 404 ? Poll::Ended : Poll::Waiting; // no answer: ask again
}

Account::Check Account::check()
{
    std::string token, addr;
    {
        std::lock_guard<std::mutex> l(m_lock);
        load();
        token = m_token; addr = m_token_address;
    }
    if (token.empty()) return Check::SignedOut;
    const Reply r = request("GET", addr + "/api/studio/me", {}, token);
    if (r.status != 200 && r.status != 401) return Check::NoAnswer;
    std::lock_guard<std::mutex> l(m_lock);
    if (token != m_token) return m_person.ok() ? Check::Good : Check::SignedOut; // somebody else signed in meanwhile
    if (r.status == 200) {
        const Person p = person_of(parse(r.body));
        if (p.ok() && p.id == m_person.id) m_person.name = p.name;
        return Check::Good;
    }
    drop();
    return m_person.ok() ? Check::Good : Check::SignedOut;
}

std::string Account::token_address()
{
    std::lock_guard<std::mutex> l(m_lock);
    load();
    return m_token_address;
}

long Account::put_ticket(const std::string &user, const std::string &address, const std::string &id, const std::string &body)
{
    std::string token;
    {
        std::lock_guard<std::mutex> l(m_lock);
        load();
        if (m_person.id != user || m_token_address != address) return 0;
        token = m_token;
    }
    return token.empty() ? 0 : request("PUT", address + "/api/studio/tickets/" + id, body, token).status;
}

bool Account::end_token(const std::string &address, const std::string &token)
{
    if (token.empty()) return true;
    const long status = request("POST", address + "/api/studio/signout", "{}", token).status;
    return status == 200 || status == 401; // 401: ATLAS had forgotten it already
}

}} // namespace
