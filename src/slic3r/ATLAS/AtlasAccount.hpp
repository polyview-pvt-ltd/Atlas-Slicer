// Atlas Slicer: who is signed in to ATLAS on this computer.
// ATLAS is the office stockroom system. The person signs in to it in the browser; this program only gets a token that
// can do a few fixed things there. It never sees the password. Nothing here touches the Bambu account.
#ifndef slic3r_AtlasAccount_hpp_
#define slic3r_AtlasAccount_hpp_

#include <mutex>
#include <string>

namespace Slic3r { namespace Atlas {

struct Reply
{
    long        status{0}; // 0 = no answer
    std::string body;
};

struct SignIn // one sign-in that waits for its person
{
    std::string address, id, secret, code;
    int         seconds{0};
};

struct Person
{
    std::string id, name;
    bool        ok() const { return !id.empty(); }
};

class Account
{
public:
    static Account &get();

    std::string address() const;       // https://… , without a slash at the end (main thread only: reads the settings)
    Person      person();              // who is signed in; empty = nobody

    // These wait for ATLAS (up to about 20 seconds): call them from a worker thread only.
    bool begin(SignIn &s, const std::string &pc, std::string &error); // s.address is filled in by the caller
    enum class Poll { Waiting, Done, Ended };
    Poll poll(const SignIn &s, std::string &token, Person &who);
    enum class Check { Good, SignedOut, NoAnswer };
    Check check();                     // asks ATLAS whether the token still counts; forgets it when it does not
    static bool end_token(const std::string &address, const std::string &token); // tells ATLAS to forget it; false: no answer

    // Sends a print ticket with the sign-in of this person. 0: no answer, or somebody else (or nobody) is signed in.
    long put_ticket(const std::string &user, const std::string &address, const std::string &id, const std::string &body);
    std::string token_address();       // the ATLAS the sign-in belongs to

    void keep(const std::string &address, const std::string &token, const Person &who);
    std::string forget(std::string &address); // signs out on this computer; gives the token and its address back, for end_token

private:
    Account() = default;
    void load();
    void drop();                       // forgets the token, here and in the file (unless the file holds a newer one)
    std::mutex  m_lock;
    bool        m_loaded{false};
    std::string m_token, m_token_address;
    Person      m_person;
};

}} // namespace

#endif
