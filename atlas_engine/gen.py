# Takes Bambu's files fresh from the source at every build. Nothing in them is edited. gen.py <source folder> <target>
import sys,os,re,shutil
S,T=sys.argv[1:3]; os.makedirs(T,exist_ok=True); G=S+'/src/slic3r/GUI/'
def body(file,start,must=True):
    L=open(file,encoding='utf-8').read().split('\n'); i=next((i for i,l in enumerate(L) if l.startswith(start)),None)
    if i is None:
        if must: sys.exit('GONE FROM BAMBU: '+start+' in '+os.path.basename(file)+'. Look where it went.')
        print('not in this version:',start); return ''
    j=next(j for j in range(i+1,len(L)) if L[j].startswith('}')); return '\n'.join(L[i:j+1]).rstrip(';')+'\n'
for f in('ConfigManipulation.cpp','ConfigManipulation.hpp'): shutil.copy(G+f,T)
open(T+'/support_kind.inc','w').write(body(G+'GUI_App.cpp','bool is_soluble_filament(')+body(G+'GUI_App.cpp','bool is_support_filament(')+body(G+'GUI_App.cpp','bool has_filaments('))
open(T+'/tab_print.inc','w').write(body(G+'Tab.cpp','static void append_multi_nozzle_auto_line(',False)+body(G+'Tab.cpp','static bool is_project_support_z_distance_key(',False)+body(G+'Tab.cpp','void TabPrint::build()'))
print('taken from the source:',{f:sum(1 for _ in open(T+'/'+f,encoding='utf-8')) for f in sorted(os.listdir(T))})
