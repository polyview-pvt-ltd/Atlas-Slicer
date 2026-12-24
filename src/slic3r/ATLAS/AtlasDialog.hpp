// Atlas Slicer: the window to sign in to ATLAS or out of it, and the line in the Print window that says who prints.
#ifndef slic3r_AtlasDialog_hpp_
#define slic3r_AtlasDialog_hpp_

class wxWindow;

namespace Slic3r { namespace Atlas {

void      show_account(wxWindow *parent); // the sign-in / sign-out window
wxWindow *print_row(wxWindow *parent);    // "ATLAS: printing as Kartic   Not you?"
void      refresh_row(wxWindow *row);     // when the Print window opens: shows the name, and asks ATLAS if it still counts

}} // namespace

#endif
