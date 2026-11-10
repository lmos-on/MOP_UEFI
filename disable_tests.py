s = open('kernel.c').read()

# Disable ATA PIO test block (Step 3.3)
start = s.find('    /* ---- Step 3.3 : ATA / IDE PIO disk driver (LBA28) ----')
end = s.find('    /* ---- Step 4.1 : VFS layer + USTAR initrd ----', start)
assert start!=-1 and end!=-1
s = s[:start] + '    /* Step 3.3 ATA PIO tests DISABLED for GUI mode */\n' + s[end:]

# Disable Step 4.2 syscall test block
start = s.find('    /* ---- Step 4.2 : User Mode (Ring 3) + SYSCALL/SYSRET infrastructure ----')
end = s.find('    /* ---- Step 4.3 : ELF64 executable loader (external userspace binary) ----', start)
assert start!=-1 and end!=-1
s = s[:start] + '    /* Step 4.2 syscall tests DISABLED for GUI mode */\n' + s[end:]

# Disable Step 4.3 ELF loader block
start = s.find('    /* ---- Step 4.3 : ELF64 executable loader (external userspace binary) ----')
end = s.find('    /* Spawn the spinning workers AFTER the sleep proof.', start)
assert start!=-1 and end!=-1
s = s[:start] + '    /* Step 4.3 ELF loading DISABLED for GUI mode */\n' + s[end:]

# Disable Step 5.2 user processes block
start = s.find('    /* ---- Step 5.2 : user processes (private address spaces + fork/wait) ----')
end = s.find('    /* ---- Step 5.3 : userspace freestanding libc + /bin/init as PID 1 ----', start)
assert start!=-1 and end!=-1
s = s[:start] + '    /* Step 5.2 user process tests DISABLED for GUI mode */\n' + s[end:]

# Disable Step 5.3 init block
start = s.find('    /* ---- Step 5.3 : userspace freestanding libc + /bin/init as PID 1 ----')
end = s.find('    /* ---- Step 6.1 : ACPI shutdown, system polish & production build ----', start)
assert start!=-1 and end!=-1
s = s[:start] + '    /* Step 5.3 init tests DISABLED for GUI mode */\n' + s[end:]

# Replace final shell_run with idle yield loop
s = s.replace('    shell_init();\n    shell_run();', '    shell_init();\n    for (;;) {\n        schedule();   /* yield to Ring-3 GUI server and other tasks */\n    }')

open('kernel.c','w').write(s)
print("done")
PYEOF