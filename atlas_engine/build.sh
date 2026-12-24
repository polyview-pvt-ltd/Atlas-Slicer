#!/bin/bash
# Builds atlas-engine. usage: build.sh <Bambu Studio source tree with a finished Linux build in build/> <output file>
# Uses the compiled core only (liblibslic3r.a and its libraries), never the window library. Writes nothing into the tree.
set -eo pipefail; S=$(realpath "$1"); OUT=$(realpath -m "$2"); H=$(cd "$(dirname "$0")" && pwd); B=$S/build; T=$(mktemp -d); trap 'rm -r "$T"' EXIT
cp -r "$H"/{atlas_engine.cpp,rules.cpp,rules.hpp,stubs.cpp,shim} "$T"; python3 "$H/gen.py" "$S" "$T/gen"; cd "$T"
python3 - "$B" <<'P'
import re,sys
t=open(sys.argv[1]+'/build.ninja').read(); m=re.search(r'^build src/libslic3r/CMakeFiles/libslic3r\.dir/\S*Print\S*\.cpp\.o:.*\n((?:  .*\n)+)',t,re.M)
v=dict(l.strip().split(' = ',1) for l in m.group(1).splitlines() if ' = ' in l); f=v['FLAGS'].split(); o=[]; i=0
while i<len(f):
    if f[i]=='-include': i+=2; continue
    if f[i] in('-O3','-Winvalid-pch'): i+=1; continue
    o.append(f[i]); i+=1
open('flags.txt','w').write(' '.join([v.get('DEFINES','')]+o+[v.get('INCLUDES','')]))
i=t.index('build src/bambu-studio: CXX_EXECUTABLE'); l=re.search(r'LINK_LIBRARIES = (.*)',t[i:]).group(1).split()
bad=re.compile(r'slic3r_gui|wx|glfw|GLEW|libGL|EGL|OpenGL|imgui|imguizmo|hidapi|gtk|gdk|webkit|javascriptcore|gst|soup|secret|wayland|avcodec|swscale|avutil|swresample|-lSM|-lICE|-lX|-lGL|pango|cairo|atk|harfbuzz|gio|gobject|glib|dbus|libcurl|hpdf')
open('link.txt','w').write(' '.join(x for x in l if not bad.search(x)))
P
F="$(cat flags.txt) -I$B/src/libslic3r -I$B/src -I$S/src -I$S/src/libslic3r"
eval g++ -O1 -w $F -c atlas_engine.cpp -o atlas_engine.o & a=$!; eval g++ -O1 -w -Ishim -I. $F -c rules.cpp -o rules.o & r=$!; eval g++ -O2 -w $F -c stubs.cpp -o stubs.o & s=$!; wait $a; wait $r; wait $s
cd "$B"; g++ -O1 -pthread "$T"/{atlas_engine,stubs,rules}.o -Wl,--start-group $(cat "$T/link.txt") -Wl,--end-group -s -o "$OUT"; echo "BUILD OK $(sha256sum "$OUT" | cut -c1-64)"
