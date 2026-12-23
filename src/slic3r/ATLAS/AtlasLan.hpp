// ATLAS Studio: sends a print straight to a printer in Developer Mode, over the office network, without Bambu's network
// plug-in giving the start command. Developer Mode is Bambu's own setting on the printer for this; without it the
// printer asks for signed commands and nothing is sent. One press on Print sends one start command, never a second one.
#ifndef slic3r_AtlasLan_hpp_
#define slic3r_AtlasLan_hpp_

#include <functional>
#include <string>

namespace Slic3r { namespace Atlas {

struct LanJob
{
    std::string ip, serial, code; // code: the access code; it is never logged
    std::string file, name;       // the sliced .gcode.3mf; the name people see
    std::string from;             // this installation of Studio: two people with the same file name never overwrite each other
    int         plate{1};
    bool        internal{false};  // the printer can print from its internal storage
    bool        stick{false};     // a USB stick is in the printer
    std::string ams, ams2, nozzles, bed; // as Studio's Print window worked them out (JSON lists)
    bool        level{false}, flow{false}, vibration{false}, inspect{false}, timelapse{false}, use_ams{false}, change_assist{false}, timelapse_internal{false};
    int         auto_level{0}, auto_flow{0}, auto_offset{0}, manual_cali{-1};
    int         port_mqtt{8883}, port_ftp{990}; // other ports only in tests
};

enum class Lan { Ok, WrongCode, Canceled, Failed, Unsure }; // Unsure: the start command went out; the print may be running

struct LanAnswer
{
    Lan         how{Lan::Failed};
    std::string text; // one plain sentence for the person
};

using LanProgress = std::function<void(int stage, int percent)>; // 1 = upload, 3 = start command
using LanCancel   = std::function<bool()>;

bool        lan_direct(const std::string &serial); // the models this is switched on for
LanAnswer   lan_check(const LanJob &job, const LanCancel &cancel); // is it the right printer, open for us and free?
LanAnswer   lan_print(const LanJob &job, const LanProgress &progress, const LanCancel &cancel);
std::string lan_command(const LanJob &job, const std::string &remote, const std::string &url, const std::string &number); // for tests
std::string lan_file_name(const std::string &name, const std::string &from);

}} // namespace

#endif
