data = open('boot.asm', 'rb').read()
# Remove the stray backslash-n literal on line 136
data = data.replace(b'\\n; ====', b'; ====')
open('boot.asm', 'wb').write(data)
print('done')
PYEOF