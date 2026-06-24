#!/usr/bin/env python3
"""Generate a minimal PE32+ UEFI application that writes a string to COM1.

The produced BOOTX64.EFI runs in long mode at ring 0, so it talks to the 16550
UART (port 0x3F8) directly and then writes to the debug-exit port (0x501) to stop
the VM cleanly. It is intentionally tiny: just enough of a PE to satisfy a UEFI
PE loader (machine x86-64, EFI-application subsystem, one .text section whose raw
data is 512-byte aligned, no base relocations).

Usage: make-efi-app.py [output] [message]
"""
import struct
import sys

output = sys.argv[1] if len(sys.argv) > 1 else "BOOTX64.EFI"
message = (sys.argv[2] if len(sys.argv) > 2 else "EFI OK") + "\r\n"

# Position-independent x86-64 code: print the message to COM1, then debug-exit.
code = bytearray()
code += bytes([0x66, 0xBA, 0xF8, 0x03])  # mov dx, 0x3F8
for ch in message.encode():
    code += bytes([0xB0, ch, 0xEE])       # mov al, ch ; out dx, al
code += bytes([0x66, 0xBA, 0x01, 0x05])  # mov dx, 0x501 (debug-exit)
code += bytes([0xB0, 0x00, 0xEE])        # mov al, 0 ; out dx, al
code += bytes([0xF4, 0xEB, 0xFE])        # hlt ; jmp $

PE_OFF = 0x80
FILE_ALIGN = 0x200
TEXT_RVA = 0x1000
TEXT_RAW = 0x200

img = bytearray(0x400)
img[0:2] = b"MZ"
struct.pack_into("<I", img, 0x3C, PE_OFF)

struct.pack_into("<I", img, PE_OFF, 0x00004550)   # "PE\0\0"
struct.pack_into("<H", img, PE_OFF + 4, 0x8664)   # Machine x86-64
struct.pack_into("<H", img, PE_OFF + 6, 1)        # NumberOfSections
struct.pack_into("<H", img, PE_OFF + 20, 0xF0)    # SizeOfOptionalHeader
struct.pack_into("<H", img, PE_OFF + 22, 0x0022)  # Characteristics: EXE|LARGE_ADDR

opt = PE_OFF + 24
struct.pack_into("<H", img, opt + 0, 0x20B)       # PE32+ magic
struct.pack_into("<I", img, opt + 16, TEXT_RVA)   # AddressOfEntryPoint
struct.pack_into("<I", img, opt + 20, TEXT_RVA)   # BaseOfCode
struct.pack_into("<Q", img, opt + 24, 0)          # ImageBase 0 (PIC, load anywhere)
struct.pack_into("<I", img, opt + 32, 0x1000)     # SectionAlignment
struct.pack_into("<I", img, opt + 36, FILE_ALIGN) # FileAlignment
struct.pack_into("<I", img, opt + 56, 0x2000)     # SizeOfImage
struct.pack_into("<I", img, opt + 60, FILE_ALIGN) # SizeOfHeaders
struct.pack_into("<H", img, opt + 68, 10)         # Subsystem: EFI application
struct.pack_into("<I", img, opt + 108, 16)        # NumberOfRvaAndSizes

sec = opt + 0xF0
img[sec:sec + 8] = b".text\0\0\0"
struct.pack_into("<I", img, sec + 8, len(code))   # VirtualSize
struct.pack_into("<I", img, sec + 12, TEXT_RVA)   # VirtualAddress
struct.pack_into("<I", img, sec + 16, FILE_ALIGN) # SizeOfRawData
struct.pack_into("<I", img, sec + 20, TEXT_RAW)   # PointerToRawData (512-aligned)
struct.pack_into("<I", img, sec + 36, 0x60000020) # CODE|EXECUTE|READ

img[TEXT_RAW:TEXT_RAW + len(code)] = code
with open(output, "wb") as f:
    f.write(img)
print(f"wrote {output} ({len(img)} bytes, {len(code)} bytes of code)")
