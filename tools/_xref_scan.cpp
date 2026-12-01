
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <unordered_set>

int main(int argc, char** argv) {
    if (argc < 5) return 2;
    FILE* f = fopen(argv[1], "rb");
    if (!f) return 3;
    uint32_t text_raw = (uint32_t)strtoul(argv[2], nullptr, 0);
    uint32_t text_va  = (uint32_t)strtoul(argv[3], nullptr, 0);
    uint32_t text_sz  = (uint32_t)strtoul(argv[4], nullptr, 0);
    std::vector<uint8_t> buf(text_sz);
    _fseeki64(f, text_raw, SEEK_SET);
    fread(buf.data(), 1, text_sz, f);
    fclose(f);

    std::unordered_set<uint32_t> targets;
    std::vector<uint32_t> ordered;
    for (int i = 5; i < argc; ++i) {
        uint32_t t = (uint32_t)strtoul(argv[i], nullptr, 0);
        targets.insert(t);
        ordered.push_back(t);
    }

    // Scan for RIP-rel ModRM ((modrm & 0xC7) == 0x05) with disp32 immediately after,
    // plus E8/E9 rel32, plus 0F 80..8F rel32, and QWORD pointers if any in .rdata later.
    for (uint32_t i = 0; i + 5 <= text_sz; ++i) {
        uint8_t b = buf[i];
        int32_t disp = 0;
        memcpy(&disp, &buf[i + 1], 4);
        uint32_t target = (uint32_t)((int64_t)(text_va + i + 5) + disp);
        if ((b == 0xE8 || b == 0xE9 || (b & 0xC7) == 0x05) && targets.count(target)) {
            printf("0x%X -> 0x%X (op=0x%02X)\n", text_va + i, target, b);
        }
        // Check imm-after-ModRM (e.g. cmp/mov/test [rip+disp32], imm8/imm32 -> +1/+2/+4 bytes after disp32)
        if ((b & 0xC7) == 0x05) {
            for (int extra : {1, 2, 4}) {
                if (i + 5 + extra <= text_sz) {
                    uint32_t t2 = (uint32_t)((int64_t)(text_va + i + 5 + extra) + disp);
                    if (targets.count(t2)) {
                        printf("0x%X -> 0x%X (modrm_extra=%d)\n", text_va + i, t2, extra);
                    }
                }
            }
        }
    }
    return 0;
}
