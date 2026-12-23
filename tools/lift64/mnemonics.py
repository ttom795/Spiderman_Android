"""Mnemonic frequency over a random sample of .pdata functions (planning aid)."""
import sys, random, collections, pefile, capstone
pe = pefile.PE(sys.argv[1], fast_load=True)
pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY['IMAGE_DIRECTORY_ENTRY_EXCEPTION']])
img = pe.get_memory_mapped_image(); base = pe.OPTIONAL_HEADER.ImageBase
funcs = sorted({(r.struct.BeginAddress, r.struct.EndAddress) for r in pe.DIRECTORY_ENTRY_EXCEPTION})
random.seed(int(sys.argv[2]) if len(sys.argv) > 2 else 7)
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
c = collections.Counter(); n = 0
for b, e in random.sample(funcs, 3000):
    for i in md.disasm(img[b:e], base + b):
        c[i.mnemonic] += 1; n += 1
print(n, len(c))
for m, k in c.most_common(): print(f"{m} {k}")
