// Atlas Slicer: the print ticket. One press on Print makes one ticket: who, which job on which printer, how long, how
// many grams (also up to each layer). It is kept in a file until ATLAS has it, so nothing is lost while ATLAS is down,
// and it is only ever sent with the sign-in of the person who pressed Print. Nothing here can stop or delay a print.
#ifndef slic3r_AtlasTicket_hpp_
#define slic3r_AtlasTicket_hpp_

#include <string>

#include "AtlasEstimate.hpp"

namespace Slic3r { namespace Atlas {

struct Job
{
    std::string serial, name, file; // file: the sliced .gcode.3mf that is sent; empty = a file on the printer
    std::string way;                // cloud, lan, storage
    int         plate{1};
    std::string plugin;             // the version of Bambu's network plug-in
    Estimate    known;              // what is known without the file (a plate from Bambu's print queue)
};

class Ticket
{
public:
    explicit Ticket(const Job &job); // written down as "sending"
    ~Ticket();                       // not told how it went: "failed"
    Ticket(const Ticket &) = delete;
    Ticket &operator=(const Ticket &) = delete;
    void heard(const std::string &job_info); // what Bambu says about the job it made: its number is in it
    void done(bool sent, bool unsure = false); // unsure: the printer has the job but didn't say that it started

private:
    std::string m_id, m_number;
    bool        m_done{false};
};

void start(); // when the program starts: sends what is still waiting

}} // namespace

#endif
