s = open('sys_pc/gop_vbe.c').read()
start = s.find('/* Program the Bochs Graphics Adapter')
end = s.find('int x86_64_drivers_init', start)
assert start != -1 and end != -1
new = '''/* BGA port-I/O mode switching removed for universal VESA VBE support. */

'''
s = s[:start] + new + s[end:]
open('sys_pc/gop_vbe.c','w').write(s)
print("done")
PYEOF