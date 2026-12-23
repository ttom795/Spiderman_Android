"""Write the game's built-in HLSL (the six Quad* shaders, 0x594 bytes at
0x144f369a0, passed whole to every D3DCompile call) to a file."""
import sys, pefile
exe, out = sys.argv[1], sys.argv[2]
pe = pefile.PE(exe, fast_load=True)
img = pe.get_memory_mapped_image()
rva = 0x144f369a0 - pe.OPTIONAL_HEADER.ImageBase
open(out, 'wb').write(img[rva:rva + 0x594])
