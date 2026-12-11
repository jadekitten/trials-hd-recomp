// XexInfo: loads a XEX with XenonUtils, prints sections/imports, dumps the
// raw image, and scans code sections for the byte patterns XenonRecomp's
// TOML config needs (register save/restore helpers, setjmp/longjmp hints).
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>
#include <file.h>
#include <image.h>
#include <xex.h>
#include <disasm.h>
#include <byteswap.h>
#include <cstdlib>

struct Pattern { const char* key; std::vector<uint8_t> bytes; };

int main(int argc, char** argv)
{
    if (argc < 2) { fprintf(stderr, "usage: XexInfo <xex> [image_out]\n"); return 1; }

    auto file = LoadFile(argv[1]);
    if (file.empty()) { fprintf(stderr, "cannot read %s\n", argv[1]); return 1; }

    Image image = Image::ParseImage(file.data(), file.size());
    if (!image.data) { fprintf(stderr, "failed to load image\n"); return 1; }

    printf("base=0x%zX size=0x%X entry=0x%zX\n", image.base, image.size, image.entry_point);
    for (auto& s : image.sections)
        printf("section %-8s 0x%08zX-0x%08zX flags=%d\n", s.name.c_str(), s.base, s.base + s.size, s.flags);

    printf("symbols/imports: %zu\n", image.symbols.size());
    for (auto& sym : image.symbols)
        printf("  sym 0x%08zX %s\n", sym.address, sym.name.c_str());

    if (argc >= 3)
    {
        std::ofstream out(argv[2], std::ios::binary);
        out.write((const char*)image.data.get(), image.size);
        printf("wrote image to %s\n", argv[2]);
    }

    const Pattern patterns[] = {
        { "restgprlr_14_address", { 0xe9, 0xc1, 0xff, 0x68 } },
        { "savegprlr_14_address", { 0xf9, 0xc1, 0xff, 0x68 } },
        { "restfpr_14_address",   { 0xc9, 0xcc, 0xff, 0x70 } },
        { "savefpr_14_address",   { 0xd9, 0xcc, 0xff, 0x70 } },
        { "restvmx_14_address",   { 0x39, 0x60, 0xfe, 0xe0, 0x7d, 0xcb, 0x60, 0xce } },
        { "savevmx_14_address",   { 0x39, 0x60, 0xfe, 0xe0, 0x7d, 0xcb, 0x61, 0xce } },
        { "restvmx_64_address",   { 0x39, 0x60, 0xfc, 0x00, 0x10, 0x0b, 0x60, 0xcb } },
        { "savevmx_64_address",   { 0x39, 0x60, 0xfc, 0x00, 0x10, 0x0b, 0x61, 0xcb } },
    };

    // Dump the instructions leading up to every bctr in .text so switch
    // patterns can be identified ("bctr" mode via env var XEXINFO_BCTR).
    if (getenv("XEXINFO_BCTR"))
    {
        auto text = image.Find(".text");
        for (size_t i = 8 * 4; i + 4 <= text->size; i += 4)
        {
            uint32_t w = ByteSwap(*(uint32_t*)(text->data + i));
            if (w != 0x4E800420) continue; // bctr
            printf("BCTR 0x%08zX\n", text->base + i);
            for (int k = 10; k >= 0; k--)
            {
                ppc_insn insn;
                size_t off = i - k * 4;
                ppc::Disassemble(text->data + off, 4, text->base + off, insn);
                printf("  %08zX  %-8s %s\n", text->base + off,
                    insn.opcode ? insn.opcode->name : "??", insn.op_str);
            }
        }
        return 0;
    }

    for (auto& s : image.sections)
    {
        if (!(s.flags & SectionFlags_Code)) continue;
        for (auto& p : patterns)
        {
            for (size_t i = 0; i + p.bytes.size() <= s.size; i += 4)
            {
                if (memcmp(s.data + i, p.bytes.data(), p.bytes.size()) == 0)
                    printf("%s = 0x%08zX\n", p.key, s.base + i);
            }
        }
    }
    return 0;
}
