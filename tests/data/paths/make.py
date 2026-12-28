# Builds small programs as if on other computers, by changing the paths in the debug info.
# Run it in this folder. The results are checked in, so the tests need no compiler.
import os, re, shutil, subprocess
G="arm-none-eabi-gcc -mcpu=cortex-m33 -mthumb -g -O1 -S".split(); here=os.getcwd()
q=lambda s:s.replace('\\','\\\\')
def mk(n,cd,m,h):
    os.makedirs('z',exist_ok=True)
    for f,p,o in (('m',m,'src/main.c'),('h',h,'other/helper.c')):
        subprocess.check_call(G+[o,'-o',f'z/{f}.s']); s=open(f'z/{f}.s').read()
        s=s.replace(here+'\\000',q(cd)+'\\000').replace(o+'\\000',q(p)+'\\000'); s=re.sub(r'\.file 1 ".*?"',lambda _:f'.file 0 "{q(cd)}" "{q(p)}"\n\t.file 1 "{q(p)}"',s)
        open(f'z/{f}.s','w').write(s); subprocess.check_call(['arm-none-eabi-as','-gdwarf-5','-mcpu=cortex-m33',f'{f}.s','-o',f'{f}.o'],cwd='z')
    subprocess.check_call(['arm-none-eabi-ld','-Ttext','0x20000000','-e','main','m.o','h.o','-o',f'../{n}.elf'],cwd='z')
mk('wsl','/home/dev/fw/build','/home/dev/fw/src/main.c','../other/helper.c')
mk('windows',r'C:\Users\dev\fw\build',r'C:\Users\dev\fw\src\main.c',r'..\other\helper.c')
mk('mixed',r'C:\Users\dev\fw\build','../src/main.c','C:/Users/dev/fw/build/../other/helper.c')
mk('relative','.','src/main.c','./other/helper.c')
shutil.rmtree('z')
