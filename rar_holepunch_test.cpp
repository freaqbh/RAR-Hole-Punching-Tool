/**
 * Warning!! : Ada bug di test layer 2 yang mana terdapat bug di membaca sparse file, gunakan Windows API
 *
 *
 * rar_holepunch_test.cpp
 *
 * Program verifikasi 3-layer untuk membuktikan hole-punching aman:
 *
 *   Layer 1: CRC32 Verification
 *     Hitung CRC32 setiap file yang diekstrak, bandingkan dengan CRC32
 *     yang tersimpan di header RAR. Membuktikan file terekstrak utuh.
 *
 *   Layer 2: Sparse Region Verification
 *     Baca region yang di-punch di arsip RAR → pastikan semua 0x00.
 *     Re-parse header arsip → pastikan header masih utuh dan valid.
 *     Membuktikan hole-punch tidak merusak arsip.
 *
 *   Layer 3: Side-by-Side Comparison
 *     Bandingkan CRC32 setiap file antara folder hole-punch vs folder
 *     referensi (extracted normal via WinRAR). Membuktikan output identik.
 *
 * PENGGUNAAN:
 *   rar_holepunch_test.exe <punched.rar> <holepunch_folder> [reference_folder]
 *
 *   - punched.rar       : File RAR yang sudah di-hole-punch
 *   - holepunch_folder   : Folder hasil ekstraksi hole-punch tool
 *   - reference_folder   : (Opsional) Folder hasil ekstraksi WinRAR biasa
 *                          Jika tidak diberikan, Layer 3 di-skip.
 *
 * CARA TEST LENGKAP:
 *   1. Ekstrak RAR dengan WinRAR biasa ke folder referensi:
 *      WinRAR.exe x PlagueInc.rar C:\Games\ref\
 *   2. Jalankan hole-punch tool:
 *      rar_extract_holepunch.exe PlagueInc.rar C:\Games\hp\
 *   3. Jalankan test ini:
 *      rar_holepunch_test.exe PlagueInc.rar C:\Games\hp\ C:\Games\ref\
 *
 * KOMPILASI:
 *   g++ -o rar_holepunch_test.exe rar_holepunch_test.cpp -static
 */

// ============================================================================
// Includes & Compatibility
// ============================================================================

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif

#include <windows.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>
#include <map>
#include <algorithm>
#include <ctime>

#ifdef __MINGW32__
  #define _ftelli64 ftello64
  #define _fseeki64 fseeko64
#endif

// ============================================================================
// CRC32 Implementation (polynomial 0xEDB88320 — sama dengan RAR, ZIP, PNG)
// ============================================================================

static uint32_t g_crc32Table[256];
static bool     g_crc32Init = false;

static void InitCRC32()
{
    if (g_crc32Init) return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t crc = i;
        for (int j = 0; j < 8; j++)
            crc = (crc >> 1) ^ (crc & 1 ? 0xEDB88320U : 0);
        g_crc32Table[i] = crc;
    }
    g_crc32Init = true;
}

static uint32_t UpdateCRC32(uint32_t crc, const uint8_t* data, size_t len)
{
    for (size_t i = 0; i < len; i++)
        crc = (crc >> 8) ^ g_crc32Table[(crc ^ data[i]) & 0xFF];
    return crc;
}

// Hitung CRC32 sebuah file di disk. Return 0xFFFFFFFF jika gagal buka.
static uint32_t ComputeFileCRC32(const char* path, bool* ok)
{
    FILE* f = fopen(path, "rb");
    if (!f) { *ok = false; return 0; }

    uint32_t crc = 0xFFFFFFFF;
    uint8_t buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        crc = UpdateCRC32(crc, buf, n);
    fclose(f);

    *ok = true;
    return crc ^ 0xFFFFFFFF;
}

// ============================================================================
// RAR Header Parsing (minimal — hanya untuk mendapat daftar file + CRC + range)
// ============================================================================

static constexpr int64_t CLUSTER_SIZE = 4096;
static inline int64_t AlignDown(int64_t v, int64_t a) { return v & ~(a - 1); }
static inline int64_t AlignUp(int64_t v, int64_t a)   { return (v + a - 1) & ~(a - 1); }

static inline uint16_t LE16(const uint8_t* p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static inline uint32_t LE32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24); }

static uint64_t ReadVInt(FILE* f, int* n) {
    uint64_t r = 0; int s = 0; *n = 0;
    for (int i = 0; i < 10; i++) { int c = fgetc(f); if (c == EOF) return 0; (*n)++; r |= (uint64_t)(c & 0x7F) << s; if (!(c & 0x80)) return r; s += 7; }
    return 0;
}
static uint64_t ReadVBuf(const uint8_t* d, size_t sz, size_t* p) {
    uint64_t r = 0; int s = 0;
    for (int i = 0; i < 10 && *p < sz; i++) { uint8_t b = d[(*p)++]; r |= (uint64_t)(b & 0x7F) << s; if (!(b & 0x80)) return r; s += 7; }
    return 0;
}

struct TestFileEntry {
    std::string fileName;
    int64_t headerOffset, dataOffset, dataEnd;
    uint32_t headerSize;
    int64_t packSize, unpSize;
    uint32_t crc32;
    bool hasCRC, isDir;
    int64_t safeZeroStart, safeZeroEnd, safeZeroSize;
};

// RAR4 signature + constants
static const uint8_t RAR4_SIG[] = {0x52,0x61,0x72,0x21,0x1A,0x07,0x00};
static const uint8_t RAR5_SIG[] = {0x52,0x61,0x72,0x21,0x1A,0x07,0x01,0x00};

static void ComputeSafe(TestFileEntry& e) {
    e.safeZeroStart = AlignUp(e.dataOffset, CLUSTER_SIZE);
    e.safeZeroEnd   = AlignDown(e.dataEnd, CLUSTER_SIZE);
    e.safeZeroSize  = (e.safeZeroEnd > e.safeZeroStart) ? e.safeZeroEnd - e.safeZeroStart : 0;
}

enum RarFmt { FMT_UNKNOWN, FMT_RAR4, FMT_RAR5 };

static bool ParseRAR4(FILE* f, std::vector<TestFileEntry>& entries) {
    fseek(f, 7, SEEK_SET);
    while (!feof(f)) {
        int64_t bpos = _ftelli64(f);
        uint8_t hdr[7]; if (fread(hdr, 1, 7, f) != 7) break;
        uint8_t htype = hdr[2]; uint16_t flags = LE16(&hdr[3]); uint16_t hsz = LE16(&hdr[5]);
        if (hsz < 7) break;
        size_t remain = hsz - 7;
        std::vector<uint8_t> hdata(remain);
        if (remain > 0 && fread(hdata.data(), 1, remain, f) != remain) break;
        int64_t dataSize = 0;
        if (htype == 0x74 || htype == 0x7A) { // FILE or SERVICE
            if (remain >= 25) {
                size_t p = 0;
                uint32_t lowPack = LE32(&hdata[p]); p+=4;
                uint32_t lowUnp  = LE32(&hdata[p]); p+=4;
                p+=1; uint32_t fcrc = LE32(&hdata[p]); p+=4; p+=4; p+=1;
                uint8_t method = hdata[p]; p+=1;
                uint16_t nameSize = LE16(&hdata[p]); p+=2; p+=4;
                uint32_t hiPack=0, hiUnp=0;
                if (flags & 0x0100) { if(p+8<=remain){hiPack=LE32(&hdata[p]);p+=4;hiUnp=LE32(&hdata[p]);p+=4;} }
                int64_t packSz = ((int64_t)hiPack<<32)|lowPack;
                int64_t unpSz  = ((int64_t)hiUnp<<32)|lowUnp;
                dataSize = packSz;
                std::string fname;
                if (p+nameSize<=remain) {
                    if (flags & 0x0200) { size_t al=0; while(al<nameSize&&hdata[p+al])al++; fname.assign((char*)&hdata[p],al); }
                    else fname.assign((char*)&hdata[p],nameSize);
                }
                bool isDir = (flags & 0x00E0) == 0x00E0;
                if (htype == 0x74) {
                    TestFileEntry e={};e.fileName=fname;e.headerOffset=bpos;e.headerSize=hsz;
                    e.packSize=packSz;e.unpSize=unpSz;e.dataOffset=bpos+hsz;e.dataEnd=e.dataOffset+packSz;
                    e.crc32=fcrc;e.hasCRC=true;e.isDir=isDir;ComputeSafe(e);entries.push_back(e);
                }
            }
        } else if (flags & 0x8000) { if (remain >= 4) dataSize = LE32(&hdata[0]); }
        if (htype == 0x7B) break;
        _fseeki64(f, bpos + hsz + dataSize, SEEK_SET);
    }
    return true;
}

static bool ParseRAR5(FILE* f, std::vector<TestFileEntry>& entries) {
    fseek(f, 8, SEEK_SET);
    while (!feof(f)) {
        int64_t bpos = _ftelli64(f);
        uint8_t crcBuf[4]; if (fread(crcBuf,1,4,f)!=4) break;
        int vb=0; uint64_t blockSize = ReadVInt(f,&vb); if(!blockSize||!vb) break;
        uint32_t totalHdrSz = 4+vb+(uint32_t)blockSize;
        std::vector<uint8_t> body((size_t)blockSize);
        if (fread(body.data(),1,(size_t)blockSize,f)!=(size_t)blockSize) break;
        size_t p=0;
        uint64_t htype=ReadVBuf(body.data(),body.size(),&p);
        uint64_t bflags=ReadVBuf(body.data(),body.size(),&p);
        uint64_t extraSz=0; if(bflags&0x0001) extraSz=ReadVBuf(body.data(),body.size(),&p);
        uint64_t dataSz=0;  if(bflags&0x0002) dataSz=ReadVBuf(body.data(),body.size(),&p);
        if (htype==2||htype==3) { // FILE or SERVICE
            uint64_t fflags=ReadVBuf(body.data(),body.size(),&p);
            uint64_t unpSz=ReadVBuf(body.data(),body.size(),&p);
            ReadVBuf(body.data(),body.size(),&p); // attr
            if(fflags&0x0002){if(p+4<=body.size())p+=4;} // mtime
            uint32_t fcrc=0;bool hasCRC=false;
            if(fflags&0x0004){if(p+4<=body.size()){fcrc=LE32(&body[p]);p+=4;hasCRC=true;}}
            uint64_t compInfo=ReadVBuf(body.data(),body.size(),&p);
            ReadVBuf(body.data(),body.size(),&p); // hostOS
            uint64_t nameLen=ReadVBuf(body.data(),body.size(),&p);
            std::string fname;
            if(p+nameLen<=body.size()){fname.assign((char*)&body[p],(size_t)nameLen);p+=(size_t)nameLen;}
            bool isDir=(fflags&0x0001)!=0;
            if (htype==2) {
                TestFileEntry e={};e.fileName=fname;e.headerOffset=bpos;e.headerSize=totalHdrSz;
                e.packSize=(int64_t)dataSz;e.unpSize=(int64_t)unpSz;e.dataOffset=bpos+(int64_t)totalHdrSz;
                e.dataEnd=e.dataOffset+(int64_t)dataSz;e.crc32=fcrc;e.hasCRC=hasCRC;e.isDir=isDir;
                ComputeSafe(e);entries.push_back(e);
            }
        }
        if (htype==5) break; // ENDARC
        _fseeki64(f, bpos+(int64_t)totalHdrSz+(int64_t)dataSz, SEEK_SET);
    }
    return true;
}

static RarFmt DetectAndParse(const char* path, std::vector<TestFileEntry>& entries) {
    FILE* f = fopen(path, "rb"); if (!f) return FMT_UNKNOWN;
    uint8_t sig[8]; if(fread(sig,1,8,f)<7){fclose(f);return FMT_UNKNOWN;}
    RarFmt fmt = FMT_UNKNOWN;
    if (memcmp(sig,RAR5_SIG,8)==0) { fmt=FMT_RAR5; ParseRAR5(f,entries); }
    else if (memcmp(sig,RAR4_SIG,7)==0) { fmt=FMT_RAR4; ParseRAR4(f,entries); }
    fclose(f);
    return fmt;
}

// ============================================================================
// Helper: Format size
// ============================================================================

static const char* FmtSize(int64_t sz, char* buf, size_t bsz) {
    if (sz < 1024) snprintf(buf,bsz,"%lld B",(long long)sz);
    else if (sz < 1024*1024) snprintf(buf,bsz,"%.1f KB",sz/1024.0);
    else if (sz < 1024LL*1024*1024) snprintf(buf,bsz,"%.1f MB",sz/(1024.0*1024));
    else snprintf(buf,bsz,"%.2f GB",sz/(1024.0*1024*1024));
    return buf;
}

// ============================================================================
// Helper: Normalize path (forward slash → backslash, lowercase for comparison)
// ============================================================================

static std::string NormalizePath(const std::string& p) {
    std::string r = p;
    for (auto& c : r) { if (c == '/') c = '\\'; c = (char)tolower((unsigned char)c); }
    return r;
}

// ============================================================================
// Helper: Recursive file enumeration
// ============================================================================

static void EnumFiles(const std::string& dir, const std::string& prefix,
                      std::vector<std::string>& out)
{
    WIN32_FIND_DATAA fd;
    std::string pattern = dir + "\\*";
    HANDLE h = FindFirstFileA(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
        std::string full = dir + "\\" + fd.cFileName;
        std::string rel  = prefix.empty() ? fd.cFileName : prefix + "\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            EnumFiles(full, rel, out);
        else
            out.push_back(rel);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

// ============================================================================
// LAYER 1: CRC32 Verification
// ============================================================================

struct LayerResult {
    int pass = 0, fail = 0, skip = 0;
    bool ok() const { return fail == 0; }
};

static LayerResult RunLayer1(const std::vector<TestFileEntry>& entries, const std::string& extractDir)
{
    printf("================================================================\n");
    printf("  LAYER 1: CRC32 Verification\n");
    printf("  Bandingkan CRC32 file yang diekstrak vs CRC32 di header RAR\n");
    printf("================================================================\n\n");

    LayerResult result;

    for (const auto& e : entries)
    {
        if (e.isDir) continue;

        if (!e.hasCRC) {
            printf("  [SKIP] %-60s  (no CRC in header)\n", e.fileName.c_str());
            result.skip++;
            continue;
        }

        // Bangun path file di disk
        std::string filePath = extractDir;
        if (!filePath.empty() && filePath.back() != '\\' && filePath.back() != '/')
            filePath += '\\';
        std::string fname = e.fileName;
        for (auto& c : fname) if (c == '/') c = '\\';
        filePath += fname;

        bool ok;
        uint32_t diskCRC = ComputeFileCRC32(filePath.c_str(), &ok);

        if (!ok) {
            printf("  [FAIL] %-60s  FILE NOT FOUND\n", e.fileName.c_str());
            result.fail++;
            continue;
        }

        if (diskCRC == e.crc32) {
            printf("  [PASS] %-60s  CRC32=0x%08X\n", e.fileName.c_str(), diskCRC);
            result.pass++;
        } else {
            printf("  [FAIL] %-60s  Expected=0x%08X Got=0x%08X\n",
                   e.fileName.c_str(), e.crc32, diskCRC);
            result.fail++;
        }
    }

    printf("\n  Layer 1 Result: %d PASS, %d FAIL, %d SKIP\n\n",
           result.pass, result.fail, result.skip);
    return result;
}

// ============================================================================
// LAYER 2: Sparse Region Verification
// ============================================================================

static LayerResult RunLayer2(const char* rarPath, const std::vector<TestFileEntry>& entries)
{
    printf("================================================================\n");
    printf("  LAYER 2: Sparse Region Verification\n");
    printf("  Verifikasi: region yang di-punch = semua 0x00\n");
    printf("  Verifikasi: header RAR masih bisa di-parse (tidak rusak)\n");
    printf("================================================================\n\n");

    LayerResult result;

    // --- Part A: Verifikasi region yang di-punch semua nol ---
    printf("  --- Part A: Zero Region Check ---\n");

    FILE* f = fopen(rarPath, "rb");
    if (!f) {
        printf("  [FAIL] Tidak bisa membuka arsip: %s\n", rarPath);
        result.fail++;
        return result;
    }

    int checkedRegions = 0;
    int64_t totalZeroBytes = 0;

    for (const auto& e : entries)
    {
        if (e.isDir || e.safeZeroSize <= 0) continue;

        _fseeki64(f, e.safeZeroStart, SEEK_SET);
        int64_t remaining = e.safeZeroSize;
        bool allZero = true;
        int64_t firstNonZeroOffset = -1;

        uint8_t buf[65536];
        while (remaining > 0) {
            size_t toRead = (size_t)(remaining < (int64_t)sizeof(buf) ? remaining : (int64_t)sizeof(buf));
            size_t n = fread(buf, 1, toRead, f);
            if (n == 0) { allZero = false; break; }
            for (size_t i = 0; i < n; i++) {
                if (buf[i] != 0) {
                    allZero = false;
                    firstNonZeroOffset = e.safeZeroStart + (e.safeZeroSize - remaining) + (int64_t)i;
                    break;
                }
            }
            if (!allZero) break;
            remaining -= (int64_t)n;
        }

        char szBuf[64];
        if (allZero) {
            printf("  [PASS] %-45s  zero [%lld..%lld) %s\n",
                   e.fileName.c_str(),
                   (long long)e.safeZeroStart, (long long)e.safeZeroEnd,
                   FmtSize(e.safeZeroSize, szBuf, sizeof(szBuf)));
            result.pass++;
            totalZeroBytes += e.safeZeroSize;
        } else {
            printf("  [FAIL] %-45s  NON-ZERO at offset %lld!\n",
                   e.fileName.c_str(), (long long)firstNonZeroOffset);
            result.fail++;
        }
        checkedRegions++;
    }

    fclose(f);

    char szBuf[64];
    printf("\n  Checked %d regions, %s total zero bytes\n\n",
           checkedRegions, FmtSize(totalZeroBytes, szBuf, sizeof(szBuf)));

    // --- Part B: Header re-parse check ---
    printf("  --- Part B: Header Integrity Check ---\n");

    std::vector<TestFileEntry> reparsed;
    RarFmt fmt = DetectAndParse(rarPath, reparsed);

    if (fmt == FMT_UNKNOWN) {
        printf("  [FAIL] Arsip tidak bisa di-parse ulang — header rusak!\n");
        result.fail++;
    } else {
        printf("  Format        : RAR %s\n", fmt == FMT_RAR5 ? "5.0" : "4.x");
        printf("  Entries parsed: %zu (asli: %zu)\n", reparsed.size(), entries.size());

        if (reparsed.size() == entries.size()) {
            // Verifikasi setiap entry cocok
            bool allMatch = true;
            for (size_t i = 0; i < entries.size(); i++) {
                if (reparsed[i].fileName != entries[i].fileName ||
                    reparsed[i].packSize != entries[i].packSize ||
                    reparsed[i].unpSize  != entries[i].unpSize  ||
                    reparsed[i].crc32    != entries[i].crc32) {
                    printf("  [FAIL] Entry %zu mismatch: '%s' vs '%s'\n",
                           i, entries[i].fileName.c_str(), reparsed[i].fileName.c_str());
                    allMatch = false;
                    result.fail++;
                }
            }
            if (allMatch) {
                printf("  [PASS] Semua %zu header entries cocok (nama, ukuran, CRC)\n", entries.size());
                result.pass++;
            }
        } else {
            printf("  [FAIL] Jumlah entry berbeda! Asli=%zu Re-parse=%zu\n",
                   entries.size(), reparsed.size());
            result.fail++;
        }
    }

    printf("\n  Layer 2 Result: %d PASS, %d FAIL, %d SKIP\n\n",
           result.pass, result.fail, result.skip);
    return result;
}

// ============================================================================
// LAYER 3: Side-by-Side Comparison
// ============================================================================

static LayerResult RunLayer3(const std::string& hpDir, const std::string& refDir)
{
    printf("================================================================\n");
    printf("  LAYER 3: Side-by-Side Comparison\n");
    printf("  Bandingkan CRC32 file hole-punch vs file referensi (WinRAR)\n");
    printf("================================================================\n\n");

    LayerResult result;

    // Enumerate files di kedua folder
    std::vector<std::string> hpFiles, refFiles;
    EnumFiles(hpDir, "", hpFiles);
    EnumFiles(refDir, "", refFiles);

    printf("  Hole-punch folder : %s (%zu files)\n", hpDir.c_str(), hpFiles.size());
    printf("  Reference folder  : %s (%zu files)\n\n", refDir.c_str(), refFiles.size());

    // Bangun map referensi: normalized_path → original_path
    std::map<std::string, std::string> refMap;
    for (const auto& rf : refFiles)
        refMap[NormalizePath(rf)] = rf;

    std::map<std::string, std::string> hpMap;
    for (const auto& hf : hpFiles)
        hpMap[NormalizePath(hf)] = hf;

    // Bandingkan setiap file di hole-punch dengan referensi
    int compared = 0;
    for (const auto& hf : hpFiles)
    {
        std::string key = NormalizePath(hf);
        auto it = refMap.find(key);

        if (it == refMap.end()) {
            printf("  [WARN] %-60s  hanya ada di hole-punch\n", hf.c_str());
            result.skip++;
            continue;
        }

        std::string hpPath = hpDir + "\\" + hf;
        std::string refPath = refDir + "\\" + it->second;

        bool okHP, okRef;
        uint32_t crcHP  = ComputeFileCRC32(hpPath.c_str(), &okHP);
        uint32_t crcRef = ComputeFileCRC32(refPath.c_str(), &okRef);

        if (!okHP || !okRef) {
            printf("  [FAIL] %-60s  tidak bisa baca file\n", hf.c_str());
            result.fail++;
            continue;
        }

        if (crcHP == crcRef) {
            printf("  [PASS] %-60s  CRC32=0x%08X\n", hf.c_str(), crcHP);
            result.pass++;
        } else {
            printf("  [FAIL] %-60s  HP=0x%08X REF=0x%08X\n", hf.c_str(), crcHP, crcRef);
            result.fail++;
        }
        compared++;
    }

    // Cek file yang hanya ada di referensi
    for (const auto& rf : refFiles) {
        std::string key = NormalizePath(rf);
        if (hpMap.find(key) == hpMap.end()) {
            printf("  [WARN] %-60s  hanya ada di referensi (MISSING dari hole-punch)\n", rf.c_str());
            result.skip++;
        }
    }

    printf("\n  Compared  : %d files\n", compared);
    printf("  Layer 3 Result: %d PASS, %d FAIL, %d SKIP/WARN\n\n",
           result.pass, result.fail, result.skip);
    return result;
}

// ============================================================================
// MAIN
// ============================================================================

int main(int argc, char* argv[])
{
    InitCRC32();

    printf("================================================================\n");
    printf("  RAR Hole-Punch Verification Test\n");
    printf("  Verifikasi 3-layer bahwa hole-punching aman & benar\n");
    printf("================================================================\n\n");

    if (argc < 3) {
        printf("Penggunaan:\n");
        printf("  %s <punched.rar> <holepunch_folder> [reference_folder]\n\n", argv[0]);
        printf("Contoh:\n");
        printf("  %s PlagueInc.rar C:\\Games\\hp\\ C:\\Games\\ref\\\n\n", argv[0]);
        printf("Langkah test lengkap:\n");
        printf("  1. Ekstrak RAR dengan WinRAR biasa: UnRAR.exe x Game.rar C:\\ref\\\n");
        printf("  2. Jalankan hole-punch tool:        rar_extract_holepunch.exe Game.rar C:\\hp\\\n");
        printf("  3. Jalankan test ini:                %s Game.rar C:\\hp\\ C:\\ref\\\n", argv[0]);
        return 1;
    }

    const char* rarPath = argv[1];
    std::string hpDir   = argv[2];
    std::string refDir  = (argc >= 4) ? argv[3] : "";

    // Trim trailing slash
    while (!hpDir.empty() && (hpDir.back()=='\\' || hpDir.back()=='/')) hpDir.pop_back();
    while (!refDir.empty() && (refDir.back()=='\\' || refDir.back()=='/')) refDir.pop_back();

    // Parse RAR headers
    printf("[INIT] Parsing arsip RAR: %s\n", rarPath);
    std::vector<TestFileEntry> entries;
    RarFmt fmt = DetectAndParse(rarPath, entries);
    if (fmt == FMT_UNKNOWN) {
        fprintf(stderr, "[ERROR] Bukan file RAR yang valid.\n");
        return 1;
    }

    // Filter non-dirs
    std::vector<TestFileEntry> files;
    for (const auto& e : entries)
        if (!e.isDir) files.push_back(e);

    printf("  Format : RAR %s\n", fmt == FMT_RAR5 ? "5.0" : "4.x");
    printf("  Entries: %zu total, %zu files (non-dir)\n", entries.size(), files.size());
    printf("  HP dir : %s\n", hpDir.c_str());
    if (!refDir.empty()) printf("  Ref dir: %s\n", refDir.c_str());
    printf("\n");

    time_t startTime = time(nullptr);

    // ---- LAYER 1 ----
    LayerResult L1 = RunLayer1(entries, hpDir);

    // ---- LAYER 2 ----
    LayerResult L2 = RunLayer2(rarPath, entries);

    // ---- LAYER 3 ----
    LayerResult L3;
    bool layer3Run = false;
    if (!refDir.empty()) {
        L3 = RunLayer3(hpDir, refDir);
        layer3Run = true;
    } else {
        printf("================================================================\n");
        printf("  LAYER 3: Side-by-Side Comparison — DILEWATI\n");
        printf("  (Tidak ada reference_folder yang diberikan)\n");
        printf("================================================================\n\n");
    }

    // ---- FINAL SUMMARY ----
    time_t endTime = time(nullptr);
    int elapsed = (int)difftime(endTime, startTime);

    printf("================================================================\n");
    printf("  HASIL AKHIR\n");
    printf("================================================================\n");
    printf("  Layer 1 (CRC32 file)     : %s  (%d pass, %d fail, %d skip)\n",
           L1.ok() ? "PASS" : "FAIL", L1.pass, L1.fail, L1.skip);
    printf("  Layer 2 (Sparse + Header): %s  (%d pass, %d fail)\n",
           L2.ok() ? "PASS" : "FAIL", L2.pass, L2.fail);
    if (layer3Run)
        printf("  Layer 3 (Side-by-Side)   : %s  (%d pass, %d fail, %d warn)\n",
               L3.ok() ? "PASS" : "FAIL", L3.pass, L3.fail, L3.skip);
    else
        printf("  Layer 3 (Side-by-Side)   : SKIPPED\n");

    bool allPass = L1.ok() && L2.ok() && (!layer3Run || L3.ok());
    printf("\n  VERDICT: %s\n", allPass ? "ALL LAYERS PASSED" : "SOME LAYERS FAILED");
    printf("  Waktu  : %ds\n", elapsed);
    printf("================================================================\n\n");

    return allPass ? 0 : 1;
}
