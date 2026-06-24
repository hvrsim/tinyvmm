#!/usr/bin/env python3
"""Generate a tiny PVH-bootable ELF that prints to COM1 and exits.

The image carries the Xen PVH entry note (PT_NOTE "Xen", type 18) so tinyvmm's
PVH loader enters it in 32-bit protected mode. It writes "PVH OK" to the 16550
UART (port 0x3F8) and then writes to the debug-exit port (0x501) to stop the VM.

Usage: make-pvh-stub.py [output]
"""
import struct
import sys

output = sys.argv[1] if len(sys.argv) > 1 else "pvh-stub.elf"
ENTRY = 0x100000

# 32-bit code: print "PVH OK\n" to COM1, then debug-exit.
code = bytearray()
code += bytes([0xBA, 0xF8, 0x03, 0x00, 0x00])  # mov edx, 0x3F8
for ch in b"PVH OK\n":
    code += bytes([0xB0, ch, 0xEE])             # mov al, ch ; out dx, al
code += bytes([0xBA, 0x01, 0x05, 0x00, 0x00])  # mov edx, 0x501 (debug-exit)
code += bytes([0xB0, 0x00, 0xEE])              # mov al, 0 ; out dx, al
code += bytes([0xF4])                          # hlt

EHDR, PHDR, NPH = 64, 56, 2
note_off = EHDR + NPH * PHDR
note = struct.pack("<III", 4, 4, 18) + b"Xen\x00" + struct.pack("<I", ENTRY)
code_off = note_off + len(note)

ehdr = struct.pack(
    "<16sHHIQQQIHHHHHH",
    b"\x7fELF\x02\x01\x01\x00" + b"\x00" * 8,
    2, 62, 1, ENTRY, EHDR, 0, 0, EHDR, PHDR, NPH, 0, 0, 0,
)
ph_note = struct.pack("<IIQQQQQQ", 4, 4, note_off, 0, 0, len(note), len(note), 0)
ph_load = struct.pack("<IIQQQQQQ", 1, 5, code_off, ENTRY, ENTRY, len(code), len(code), 0)

with open(output, "wb") as f:
    f.write(ehdr + ph_note + ph_load + note + code)
print(f"wrote {output} (PVH entry {hex(ENTRY)})")
