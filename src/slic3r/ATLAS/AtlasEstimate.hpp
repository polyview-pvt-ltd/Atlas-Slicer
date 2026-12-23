// ATLAS Studio: what a sliced file (.gcode.3mf) says about its print: time, grams, and the grams used up to each layer.
// Everything is read from the finished file, so Bambu's slicing code stays untouched. No window and no network here.
#ifndef slic3r_AtlasEstimate_hpp_
#define slic3r_AtlasEstimate_hpp_

#include <functional>
#include <string>
#include <vector>

namespace Slic3r { namespace Atlas {

struct Filament
{
    int         index{0}; // 0, 1, …: as in the G-code
    std::string material, brand, colour, preset;
    long        mg{0};
};

struct Estimate
{
    long                           secs{0};
    int                            layers{0};
    std::vector<Filament>          filaments;
    std::vector<int>               at;           // layers; 0 = before the first layer (purge, prime line)
    std::vector<std::vector<long>> mg;           // for each of them: milligrams of each filament used up to its end
    std::vector<long>              at_secs;
};

// Reads the G-code line by line. lines: calls its argument with one line after the other. Needs e.filaments and e.secs.
void read_gcode(Estimate &e, const std::function<void(const std::function<void(const std::string &)> &)> &lines, size_t most_points = 400);

// plate: 1, 2, … False when the file has no slicing result for that plate.
bool read_sliced(const std::string &path, int plate, Estimate &e);

}} // namespace

#endif
