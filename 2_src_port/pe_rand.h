/* Per-run randomization of the driver image.
 *
 * EAC matches driver images by content, so a fixed kernel-mode.sys is one hash
 * that identifies every copy of this build forever. Appending a random,
 * unreferenced section changes the mapped bytes, SizeOfImage and the section
 * table while leaving every byte of the code that actually executes untouched.
 *
 * The caller supplies PE_LOG for diagnostics; without it the header is silent.
 */
#ifndef PE_RAND_H
#define PE_RAND_H

#ifndef PE_LOG
#define PE_LOG(...) ((void)0)
#endif

static unsigned pe_rand_state;

static unsigned pe_rand(void) {
    pe_rand_state = pe_rand_state * 1664525u + 1013904223u;
    return pe_rand_state >> 8;
}

static DWORD pe_align(DWORD v, DWORD a) { return (v + a - 1) & ~(a - 1); }
/* Standard PE checksum. Rewritten because the appended section changes the
 * total length, and a stale checksum is an anomaly the original image did not
 * have. */
static DWORD pe_checksum(const BYTE* b, DWORD len, DWORD skip_off) {
    DWORD sum = 0;
    for (DWORD i = 0; i < len; i += 2) {
        if (i >= skip_off && i < skip_off + 4) continue;
        WORD w = (WORD)b[i];
        if (i + 1 < len) w |= (WORD)((WORD)b[i + 1] << 8);
        sum += w;
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    sum = (sum & 0xFFFFu) + (sum >> 16);
    return sum + len;
}


static int pe_randomize_section(const wchar_t* path) {
    HANDLE h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        PE_LOG(L"driver randomize: cannot open image");
        return 0;
    }
    LARGE_INTEGER fl, qpc;
    if (!GetFileSizeEx(h, &fl) || fl.QuadPart < 0x400 || fl.QuadPart > (8 << 20)) {
        CloseHandle(h);
        return 0;
    }
    QueryPerformanceCounter(&qpc);
    pe_rand_state = (unsigned)(qpc.QuadPart ^ (qpc.QuadPart >> 32)) ^
                    (GetCurrentProcessId() * 2654435761u);

    DWORD fsize = (DWORD)fl.QuadPart;
    DWORD cap = pe_align(fsize, 0x200) + 0x4000;
    BYTE* b = (BYTE*)malloc(cap);
    if (!b) {
        CloseHandle(h);
        return 0;
    }
    DWORD got = 0;
    if (!ReadFile(h, b, fsize, &got, NULL) || got != fsize) {
        free(b);
        CloseHandle(h);
        return 0;
    }

    int ok = 0;
    if (b[0] == 'M' && b[1] == 'Z') {
        DWORD lf = *(DWORD*)(b + 0x3C);
        if (lf + 0x40 < fsize && *(DWORD*)(b + lf) == 0x00004550) {
            BYTE* coff = b + lf + 4;
            WORD nsec = *(WORD*)(coff + 2);
            WORD optsz = *(WORD*)(coff + 16);
            BYTE* opt = coff + 20;
            if (nsec > 0 && nsec < 96 && (BYTE*)opt + optsz + 40 <= b + fsize) {
                DWORD sa = *(DWORD*)(opt + 32);
                DWORD fa = *(DWORD*)(opt + 36);
                DWORD hdr = *(DWORD*)(opt + 60);
                BYTE* st = opt + optsz;
                if (sa >= 0x200 && fa >= 0x200 && (sa & (sa - 1)) == 0 &&
                    (fa & (fa - 1)) == 0 && st + 40 * (nsec + 1) <= b + hdr) {
                    BYTE* last = st + 40 * (nsec - 1);
                    DWORD lva = *(DWORD*)(last + 12);
                    DWORD lvs = *(DWORD*)(last + 8);
                    DWORD lrs = *(DWORD*)(last + 16);
                    DWORD nva = pe_align(lva + (lvs > lrs ? lvs : lrs), sa);
                    DWORD nsz = (pe_rand() % 0xE00) & ~(fa - 1);
                    if (nsz < fa) nsz = fa;
                    DWORD raw = pe_align(fsize, fa);
                    if (raw + nsz <= cap) {
                        memset(b + fsize, 0, raw - fsize);
                        for (DWORD i = 0; i < nsz; ++i) b[raw + i] = (BYTE)pe_rand();
                        BYTE* ns = st + 40 * nsec;
                        static const char alnum[] = "abcdefghijklmnopqrstuvwxyz0123456789";
                        memset(ns, 0, 40);
                        ns[0] = '.'; ns[1] = 'r'; ns[2] = 'n'; ns[3] = 'd';
                        for (int i = 4; i < 8; ++i) ns[i] = alnum[pe_rand() % 36];
                        *(DWORD*)(ns + 8) = nsz;
                        *(DWORD*)(ns + 12) = nva;
                        *(DWORD*)(ns + 16) = nsz;
                        *(DWORD*)(ns + 20) = raw;
                        *(DWORD*)(ns + 36) = 0x40000040;
                        *(WORD*)(coff + 2) = (WORD)(nsec + 1);
                        *(DWORD*)(coff + 4) = pe_rand() ^ GetTickCount();
                        *(DWORD*)(opt + 56) = pe_align(nva + nsz, sa);
                        DWORD total = raw + nsz;
                        *(DWORD*)(opt + 64) = pe_checksum(b, total, (DWORD)(opt + 64 - b));
                        SetFilePointer(h, 0, NULL, FILE_BEGIN);
                        DWORD wrote = 0;
                        ok = WriteFile(h, b, total, &wrote, NULL) && wrote == total;
                        if (ok && SetEndOfFile(h))
                            PE_LOG(L"driver image randomized: +0x%lX bytes, image 0x%lX",
                                   nsz, *(DWORD*)(opt + 56));
                        else
                            ok = 0;
                    }
                }
            }
        }
    }
    free(b);
    CloseHandle(h);
    if (!ok) PE_LOG(L"driver randomize: skipped (unexpected image layout)");
    return ok;
}

#endif /* PE_RAND_H */
