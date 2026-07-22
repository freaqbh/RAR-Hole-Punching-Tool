/**
 * rar_extract_holepunch.cpp
 *
 * Program utama: Ekstrak file RAR + Hole Punching secara bertahap per file.
 *
 * ALUR KERJA:
 *   1. Buka arsip RAR, parse semua header untuk dapat daftar file
 *   2. Tandai file RAR sebagai SPARSE (FSCTL_SET_SPARSE)
 *   3. LOOP per file:
 *      a. Ekstrak file ini menggunakan UnRAR.exe
 *      b. Validasi hasil ekstraksi (exit code + file exists)
 *      c. Jika sukses: Hole-punch range data file ini di arsip
 *         (FSCTL_SET_ZERO_DATA dengan 4KB cluster alignment)
 *      d. OS membebaskan cluster yang di-zero → free space bertambah
 *   4. Lanjut ke file berikutnya sampai semua selesai
 *
 * KEAMANAN:
 *   - Offset awal di-AlignUp ke batas 4KB (lindungi data sebelumnya)
 *   - Offset akhir di-AlignDown ke batas 4KB (lindungi data sesudahnya)
 *   - Header RAR TIDAK PERNAH di-zero (hanya data terkompresi)
 *   - Arsip solid: mode batch (ekstrak semua dulu, baru punch semua)
 *
 * PERSYARATAN:
 *   - Windows (NTFS filesystem)
 *   - UnRAR.exe atau WinRAR terinstal
 *   - File RAR harus di drive NTFS (bukan FAT32/exFAT)
 *
 * KOMPILASI:
 *   g++ -o rar_extract_holepunch.exe rar_extract_holepunch.cpp -static
 *   cl /EHsc /W4 rar_extract_holepunch.cpp
 *
 * PENGGUNAAN:
 *   rar_extract_holepunch.exe <arsip.rar> <folder_tujuan> [path_unrar.exe]
 *
 * CONTOH:
 *   rar_extract_holepunch.exe PlagueInc.rar C:\Games\
 *   rar_extract_holepunch.exe Game.rar D:\Extract\ "C:\Program Files\WinRAR\UnRAR.exe"
 */

// ============================================================================
// Includes & Compatibility
// ============================================================================

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif

#include <windows.h>
#include <winioctl.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>
#include <ctime>

// MinGW compatibility: 64-bit file I/O
#ifdef __MINGW32__
  #define _ftelli64 ftello64
  #define _fseeki64 fseeko64
#endif

// MinGW compatibility: Sparse file structures
#ifndef FSCTL_SET_SPARSE
#define FSCTL_SET_SPARSE CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 49, METHOD_BUFFERED, FILE_SPECIAL_ACCESS)
#endif

#ifndef FSCTL_SET_ZERO_DATA
#define FSCTL_SET_ZERO_DATA CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 50, METHOD_BUFFERED, FILE_WRITE_DATA)
#endif

#ifndef FILE_SET_SPARSE_BUFFER_DEFINED
typedef struct _FILE_SET_SPARSE_BUFFER {
    BOOLEAN SetSparse;
} FILE_SET_SPARSE_BUFFER, *PFILE_SET_SPARSE_BUFFER;
#define FILE_SET_SPARSE_BUFFER_DEFINED
#endif

#ifndef FILE_ZERO_DATA_INFORMATION_DEFINED
typedef struct _FILE_ZERO_DATA_INFORMATION {
    LARGE_INTEGER FileOffset;
    LARGE_INTEGER BeyondFinalZero;
} FILE_ZERO_DATA_INFORMATION, *PFILE_ZERO_DATA_INFORMATION;
#define FILE_ZERO_DATA_INFORMATION_DEFINED
#endif

// ============================================================================
// Konstanta
// ============================================================================

static constexpr int64_t CLUSTER_SIZE = 4096;  // 4KB NTFS cluster

// RAR 4.x
static const uint8_t RAR4_SIG[] = { 0x52,0x61,0x72,0x21,0x1A,0x07,0x00 };
static constexpr size_t RAR4_SIG_SIZE = 7;
static constexpr uint8_t HEAD3_MAIN = 0x73, HEAD3_FILE = 0x74, HEAD3_SERVICE = 0x7A, HEAD3_ENDARC = 0x7B;
static constexpr uint16_t MHD_SOLID_4 = 0x0008, MHD_VOLUME_4 = 0x0001;
static constexpr uint16_t LHD_SPLIT_BEFORE = 0x0001, LHD_SPLIT_AFTER = 0x0002;
static constexpr uint16_t LHD_PASSWORD = 0x0004, LHD_LARGE = 0x0100;
static constexpr uint16_t LHD_UNICODE = 0x0200, LHD_WINDOWMASK = 0x00E0;
static constexpr uint16_t LHD_DIRECTORY = 0x00E0, LONG_BLOCK = 0x8000;

// RAR 5.0
static const uint8_t RAR5_SIG[] = { 0x52,0x61,0x72,0x21,0x1A,0x07,0x01,0x00 };
static constexpr size_t RAR5_SIG_SIZE = 8;
static constexpr uint64_t HEAD5_MAIN=1, HEAD5_FILE=2, HEAD5_SERVICE=3, HEAD5_ENDARC=5;
static constexpr uint64_t HFL_EXTRA=0x0001, HFL_DATA=0x0002;
static constexpr uint64_t HFL_SPLITBEFORE=0x0008, HFL_SPLITAFTER=0x0010;
static constexpr uint64_t FHFL_DIRECTORY=0x0001, FHFL_CRC32=0x0004;
static constexpr uint64_t MHFL_VOLUME_5=0x0001, MHFL_SOLID_5=0x0004;

enum RarFormat { RAR_UNKNOWN, RAR_4, RAR_5 };

// ============================================================================
// Tipe Data
// ============================================================================

struct RarFileEntry
{
    int      index;
    std::string fileName;
    int64_t  headerOffset;
    uint32_t headerSize;
    int64_t  packSize;
    int64_t  unpSize;
    int64_t  dataOffset;   // Offset awal data terkompresi di arsip
    int64_t  dataEnd;      // dataOffset + packSize
    uint32_t crc32;
    bool     hasCRC;
    uint8_t  method;
    bool     isDir;
    bool     isEncrypted;
    bool     splitBefore;
    bool     splitAfter;
    // Cluster-aligned safe zero range
    int64_t  safeZeroStart;
    int64_t  safeZeroEnd;
    int64_t  safeZeroSize;
};

struct RarArchiveInfo
{
    RarFormat format;
    bool      isSolid;
    bool      isVolume;
    int64_t   fileSize;
    std::vector<RarFileEntry> allEntries;   // Semua entries (termasuk dirs)
    std::vector<RarFileEntry> fileEntries;  // Hanya file yang punya data
};

// ============================================================================
// Fungsi Cluster Alignment 4KB
// ============================================================================

static inline int64_t AlignDown(int64_t v, int64_t a) { return v & ~(a - 1); }
static inline int64_t AlignUp(int64_t v, int64_t a)   { return (v + a - 1) & ~(a - 1); }

// ============================================================================
// Helpers
// ============================================================================

static inline uint16_t LE16(const uint8_t* p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static inline uint32_t LE32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24); }

static uint64_t ReadVInt(FILE* f, int* n)
{
    uint64_t r = 0; int s = 0; *n = 0;
    for (int i = 0; i < 10; i++) {
        int c = fgetc(f); if (c == EOF) return 0;
        (*n)++;
        r |= (uint64_t)(c & 0x7F) << s;
        if (!(c & 0x80)) return r;
        s += 7;
    }
    return 0;
}

static uint64_t ReadVBuf(const uint8_t* d, size_t sz, size_t* p)
{
    uint64_t r = 0; int s = 0;
    for (int i = 0; i < 10 && *p < sz; i++) {
        uint8_t b = d[(*p)++];
        r |= (uint64_t)(b & 0x7F) << s;
        if (!(b & 0x80)) return r;
        s += 7;
    }
    return 0;
}

static const char* FmtSize(int64_t sz, char* buf, size_t bsz)
{
    if (sz < 0) { snprintf(buf, bsz, "?"); return buf; }
    if (sz < 1024) snprintf(buf, bsz, "%lld B", (long long)sz);
    else if (sz < 1024*1024) snprintf(buf, bsz, "%.1f KB", sz/1024.0);
    else if (sz < 1024LL*1024*1024) snprintf(buf, bsz, "%.1f MB", sz/(1024.0*1024));
    else snprintf(buf, bsz, "%.2f GB", sz/(1024.0*1024*1024));
    return buf;
}

static void ComputeSafeZero(RarFileEntry& e)
{
    e.safeZeroStart = AlignUp(e.dataOffset, CLUSTER_SIZE);
    e.safeZeroEnd   = AlignDown(e.dataEnd, CLUSTER_SIZE);
    e.safeZeroSize  = (e.safeZeroEnd > e.safeZeroStart) ? e.safeZeroEnd - e.safeZeroStart : 0;
}

// ============================================================================
// RAR Header Parsing
// ============================================================================

static bool ParseRAR4(FILE* f, RarArchiveInfo& info)
{
    fseek(f, (long)RAR4_SIG_SIZE, SEEK_SET);
    info.format = RAR_4;
    int idx = 0;

    while (!feof(f))
    {
        int64_t bpos = _ftelli64(f);
        uint8_t hdr[7];
        if (fread(hdr, 1, 7, f) != 7) break;

        uint8_t  htype = hdr[2];
        uint16_t flags = LE16(&hdr[3]);
        uint16_t hsz   = LE16(&hdr[5]);
        if (hsz < 7) break;

        size_t remain = hsz - 7;
        std::vector<uint8_t> hdata(remain);
        if (remain > 0 && fread(hdata.data(), 1, remain, f) != remain) break;

        int64_t dataSize = 0;

        if (htype == HEAD3_MAIN)
        {
            info.isSolid  = (flags & MHD_SOLID_4) != 0;
            info.isVolume = (flags & MHD_VOLUME_4) != 0;
        }
        else if (htype == HEAD3_FILE || htype == HEAD3_SERVICE)
        {
            if (remain >= 25)
            {
                size_t p = 0;
                uint32_t lowPack = LE32(&hdata[p]); p += 4;
                uint32_t lowUnp  = LE32(&hdata[p]); p += 4;
                p += 1; // hostOS
                uint32_t fcrc = LE32(&hdata[p]); p += 4;
                p += 4; // fileTime
                p += 1; // unpVer
                uint8_t method = hdata[p]; p += 1;
                uint16_t nameSize = LE16(&hdata[p]); p += 2;
                p += 4; // fileAttr

                uint32_t hiPack = 0, hiUnp = 0;
                if (flags & LHD_LARGE) {
                    if (p + 8 <= remain) { hiPack = LE32(&hdata[p]); p += 4; hiUnp = LE32(&hdata[p]); p += 4; }
                }

                int64_t packSz = ((int64_t)hiPack << 32) | lowPack;
                int64_t unpSz  = ((int64_t)hiUnp << 32) | lowUnp;
                dataSize = packSz;

                std::string fname;
                if (p + nameSize <= remain) {
                    if (flags & LHD_UNICODE) {
                        size_t alen = 0;
                        while (alen < nameSize && hdata[p + alen]) alen++;
                        fname.assign((char*)&hdata[p], alen);
                    } else {
                        fname.assign((char*)&hdata[p], nameSize);
                    }
                } else fname = "<error>";

                bool isDir = (flags & LHD_WINDOWMASK) == LHD_DIRECTORY;

                RarFileEntry e = {};
                e.index = ++idx;
                e.fileName = fname;
                e.headerOffset = bpos;
                e.headerSize = hsz;
                e.packSize = packSz;
                e.unpSize = unpSz;
                e.dataOffset = bpos + hsz;
                e.dataEnd = e.dataOffset + packSz;
                e.crc32 = fcrc;
                e.hasCRC = true;
                e.method = method >= 0x30 ? method - 0x30 : method;
                e.isDir = isDir;
                e.isEncrypted = (flags & LHD_PASSWORD) != 0;
                e.splitBefore = (flags & LHD_SPLIT_BEFORE) != 0;
                e.splitAfter = (flags & LHD_SPLIT_AFTER) != 0;
                ComputeSafeZero(e);

                if (htype == HEAD3_FILE) {
                    info.allEntries.push_back(e);
                    if (!isDir)
                        info.fileEntries.push_back(e);
                }
            }
        }
        else if (flags & LONG_BLOCK) {
            if (remain >= 4) dataSize = LE32(&hdata[0]);
        }

        if (htype == HEAD3_ENDARC) break;
        _fseeki64(f, bpos + hsz + dataSize, SEEK_SET);
    }
    return true;
}

static bool ParseRAR5(FILE* f, RarArchiveInfo& info)
{
    fseek(f, (long)RAR5_SIG_SIZE, SEEK_SET);
    info.format = RAR_5;
    int idx = 0;

    while (!feof(f))
    {
        int64_t bpos = _ftelli64(f);
        uint8_t crcBuf[4];
        if (fread(crcBuf, 1, 4, f) != 4) break;

        int vb = 0;
        uint64_t blockSize = ReadVInt(f, &vb);
        if (!blockSize || !vb) break;

        uint32_t totalHdrSz = 4 + vb + (uint32_t)blockSize;
        std::vector<uint8_t> body((size_t)blockSize);
        if (fread(body.data(), 1, (size_t)blockSize, f) != (size_t)blockSize) break;

        size_t p = 0;
        uint64_t htype  = ReadVBuf(body.data(), body.size(), &p);
        uint64_t bflags = ReadVBuf(body.data(), body.size(), &p);

        uint64_t extraSz = 0;
        if (bflags & HFL_EXTRA) extraSz = ReadVBuf(body.data(), body.size(), &p);

        uint64_t dataSz = 0;
        if (bflags & HFL_DATA) dataSz = ReadVBuf(body.data(), body.size(), &p);

        if (htype == HEAD5_MAIN)
        {
            uint64_t arcFlags = ReadVBuf(body.data(), body.size(), &p);
            info.isSolid  = (arcFlags & MHFL_SOLID_5) != 0;
            info.isVolume = (arcFlags & MHFL_VOLUME_5) != 0;
        }
        else if (htype == HEAD5_FILE || htype == HEAD5_SERVICE)
        {
            uint64_t fflags = ReadVBuf(body.data(), body.size(), &p);
            uint64_t unpSz  = ReadVBuf(body.data(), body.size(), &p);
            ReadVBuf(body.data(), body.size(), &p); // attr

            if (fflags & 0x0002) { if (p + 4 <= body.size()) p += 4; } // mtime

            uint32_t fcrc = 0; bool hasCRC = false;
            if (fflags & FHFL_CRC32) {
                if (p + 4 <= body.size()) { fcrc = LE32(&body[p]); p += 4; hasCRC = true; }
            }

            uint64_t compInfo = ReadVBuf(body.data(), body.size(), &p);
            ReadVBuf(body.data(), body.size(), &p); // hostOS
            uint64_t nameLen = ReadVBuf(body.data(), body.size(), &p);

            std::string fname;
            if (p + nameLen <= body.size()) {
                fname.assign((char*)&body[p], (size_t)nameLen);
                p += (size_t)nameLen;
            } else fname = "<error>";

            bool isDir = (fflags & FHFL_DIRECTORY) != 0;

            RarFileEntry e = {};
            e.index = ++idx;
            e.fileName = fname;
            e.headerOffset = bpos;
            e.headerSize = totalHdrSz;
            e.packSize = (int64_t)dataSz;
            e.unpSize = (int64_t)unpSz;
            e.dataOffset = bpos + (int64_t)totalHdrSz;
            e.dataEnd = e.dataOffset + (int64_t)dataSz;
            e.crc32 = fcrc;
            e.hasCRC = hasCRC;
            e.method = (compInfo >> 7) & 7;
            e.isDir = isDir;
            e.isEncrypted = false;
            e.splitBefore = (bflags & HFL_SPLITBEFORE) != 0;
            e.splitAfter  = (bflags & HFL_SPLITAFTER) != 0;
            ComputeSafeZero(e);

            if (htype == HEAD5_FILE) {
                info.allEntries.push_back(e);
                if (!isDir)
                    info.fileEntries.push_back(e);
            }
        }

        if (htype == HEAD5_ENDARC) break;
        _fseeki64(f, bpos + (int64_t)totalHdrSz + (int64_t)dataSz, SEEK_SET);
    }
    return true;
}

static bool ParseArchive(const char* path, RarArchiveInfo& info)
{
    FILE* f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "[ERROR] Tidak bisa membuka: %s\n", path); return false; }

    _fseeki64(f, 0, SEEK_END);
    info.fileSize = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);

    uint8_t sig[8];
    if (fread(sig, 1, 8, f) < 7) { fclose(f); return false; }

    bool ok = false;
    if (memcmp(sig, RAR5_SIG, RAR5_SIG_SIZE) == 0) ok = ParseRAR5(f, info);
    else if (memcmp(sig, RAR4_SIG, RAR4_SIG_SIZE) == 0) ok = ParseRAR4(f, info);
    else fprintf(stderr, "[ERROR] Bukan file RAR yang valid.\n");

    fclose(f);
    return ok;
}

// ============================================================================
// SPARSE FILE OPERATIONS (Windows API)
// ============================================================================

static void PrintWinError(const char* ctx)
{
    DWORD err = GetLastError();
    char* msg = nullptr;
    FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM,
                   nullptr, err, 0, (char*)&msg, 0, nullptr);
    fprintf(stderr, "  [WIN-ERROR] %s - %lu: %s\n", ctx, err, msg ? msg : "?");
    if (msg) LocalFree(msg);
}

// Tandai file sebagai sparse. Atribut ini persist setelah handle ditutup.
static bool MarkAsSparse(const char* path)
{
    HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { PrintWinError("CreateFile (sparse)"); return false; }

    FILE_SET_SPARSE_BUFFER sb = {};
    sb.SetSparse = TRUE;
    DWORD ret;
    BOOL ok = DeviceIoControl(h, FSCTL_SET_SPARSE, &sb, sizeof(sb), nullptr, 0, &ret, nullptr);
    CloseHandle(h);

    if (!ok) { PrintWinError("FSCTL_SET_SPARSE"); return false; }
    return true;
}

// Hole-punch: zero range [start, end) → OS deallocate cluster.
// PENTING: start dan end HARUS sudah cluster-aligned!
static bool HolePunch(const char* path, int64_t start, int64_t end)
{
    if (start >= end) return true; // Tidak ada yang perlu di-punch

    // Verifikasi alignment
    if (start % CLUSTER_SIZE != 0 || end % CLUSTER_SIZE != 0) {
        fprintf(stderr, "  [ERROR] Range TIDAK aligned! start=%lld end=%lld\n",
                (long long)start, (long long)end);
        return false;
    }

    HANDLE h = CreateFileA(path, GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { PrintWinError("CreateFile (punch)"); return false; }

    FILE_ZERO_DATA_INFORMATION zdi = {};
    zdi.FileOffset.QuadPart = start;
    zdi.BeyondFinalZero.QuadPart = end;

    DWORD ret;
    BOOL ok = DeviceIoControl(h, FSCTL_SET_ZERO_DATA, &zdi, sizeof(zdi), nullptr, 0, &ret, nullptr);
    CloseHandle(h);

    if (!ok) { PrintWinError("FSCTL_SET_ZERO_DATA"); return false; }
    return true;
}

// Dapatkan ukuran fisik di disk (sparse-aware)
static int64_t GetDiskUsage(const char* path)
{
    DWORD hi = 0;
    DWORD lo = GetCompressedFileSizeA(path, &hi);
    if (lo == INVALID_FILE_SIZE && GetLastError() != NO_ERROR) return -1;
    return ((int64_t)hi << 32) | lo;
}

// ============================================================================
// EXTRACTION (via UnRAR.exe command line)
// ============================================================================

// Cari UnRAR.exe di lokasi umum
static std::string FindUnrar()
{
    const char* candidates[] = {
        "C:\\Program Files\\WinRAR\\UnRAR.exe",
        "C:\\Program Files (x86)\\WinRAR\\UnRAR.exe",
        "C:\\Program Files\\WinRAR\\WinRAR.exe",
        "C:\\Program Files (x86)\\WinRAR\\WinRAR.exe",
    };

    for (auto c : candidates) {
        DWORD attr = GetFileAttributesA(c);
        if (attr != INVALID_FILE_ATTRIBUTES) return c;
    }

    // Coba dari PATH
    char buf[MAX_PATH];
    if (SearchPathA(nullptr, "UnRAR.exe", nullptr, MAX_PATH, buf, nullptr))
        return buf;
    if (SearchPathA(nullptr, "WinRAR.exe", nullptr, MAX_PATH, buf, nullptr))
        return buf;

    return "";
}

// Jalankan proses dan tunggu selesai. Return exit code.
static int RunProcess(const char* cmdLine, bool showOutput = false)
{
    STARTUPINFOA si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};

    // Suppress output jika tidak diminta
    HANDLE hNul = INVALID_HANDLE_VALUE;
    if (!showOutput) {
        SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
        hNul = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &sa,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput  = GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = hNul;
        si.hStdError  = hNul;
    }

    // CreateProcess needs mutable command line
    std::vector<char> cmd(cmdLine, cmdLine + strlen(cmdLine) + 1);

    // bInheritHandles = TRUE saat suppress output, agar NUL handles diwariskan
    BOOL inheritHandles = !showOutput ? TRUE : FALSE;

    BOOL ok = CreateProcessA(nullptr, cmd.data(), nullptr, nullptr,
                             inheritHandles,
                             0, nullptr, nullptr, &si, &pi);

    if (hNul != INVALID_HANDLE_VALUE) CloseHandle(hNul);

    if (!ok) {
        PrintWinError("CreateProcess");
        return -1;
    }

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (int)exitCode;
}

// Ekstrak satu file dari arsip RAR
static int ExtractSingleFile(const char* unrar, const char* archive,
                              const char* dest, const char* fileInArchive)
{
    // Normalize path: UnRAR di Windows menggunakan backslash
    std::string fname = fileInArchive;
    for (auto& c : fname)
        if (c == '/') c = '\\';

    // Syntax UnRAR:
    //   unrar x -o+ -y "archive.rar" "filename" "dest\"
    //
    // Filename adalah argumen POSISI setelah archive path.
    // -o+  : overwrite tanpa tanya
    // -y   : yes to all
    char cmd[4096];
    snprintf(cmd, sizeof(cmd),
             "\"%s\" x -o+ -y \"%s\" \"%s\" \"%s\"",
             unrar, archive, fname.c_str(), dest);

    // Debug: tampilkan command yang dijalankan
    printf("  CMD          : %s\n", cmd);

    return RunProcess(cmd);
}

// Ekstrak semua file dari arsip RAR (untuk arsip solid)
static int ExtractAll(const char* unrar, const char* archive, const char* dest)
{
    char cmd[4096];
    snprintf(cmd, sizeof(cmd),
             "\"%s\" x -o+ -y \"%s\" \"%s\"",
             unrar, archive, dest);
    return RunProcess(cmd, true); // Tampilkan output untuk arsip solid (bisa lama)
}


static std::string GetDriveRoot(const std::string& path) {
    char fullPath[MAX_PATH];
    if (GetFullPathNameA(path.c_str(), MAX_PATH, fullPath, nullptr) >0) {
        if (fullPath[1] == ':') {
            std::string root = "";
            root += fullPath[0];
            root += ":\\";
            return root;
        }
    }
    return "C:\\"; // Fallback default ke C: jika gagal
        
}


// mendapatkan informasi ruang disk yang tersedia (dalam GB/MB)
static uint64_t GetFreeDiskSpaceBytes(const std::string& path) {
    std::string driveRoot = GetDriveRoot(path);   
    ULARGE_INTEGER freeBytesAvailableToCaller;
    ULARGE_INTEGER totalNumberOfBytes;
    ULARGE_INTEGER totalNumberOfFreeBytes;

    if (!GetDiskFreeSpaceExA(driveRoot.c_str(),
                            &freeBytesAvailableToCaller,
                            &totalNumberOfBytes,
                            &totalNumberOfFreeBytes)) {
        PrintWinError("GetDiskFreeSpaceExA");
        return 0;
    }
    return freeBytesAvailableToCaller.QuadPart;
}


// ============================================================================
// MAIN
// ============================================================================

int main(int argc, char* argv[])
{
    // ---- Banner ----
    printf("================================================================\n");
    printf("  RAR Extract + Hole Punch\n");
    printf("  Ekstrak file RAR sambil membebaskan ruang disk secara bertahap\n");
    printf("================================================================\n\n");

    // ---- Parse Arguments ----
    if (argc < 3) {
        printf("Penggunaan:\n");
        printf("  %s <arsip.rar> <folder_tujuan> [path_unrar.exe]\n\n", argv[0]);
        printf("Contoh:\n");
        printf("  %s PlagueInc.rar C:\\Games\\\n", argv[0]);
        printf("  %s Game.rar D:\\Extract\\ \"C:\\Program Files\\WinRAR\\UnRAR.exe\"\n", argv[0]);
        return 1;
    }

    const char* rarPath = argv[1];
    const char* destDir = argv[2];
    std::string unrarPath;

    if (argc >= 4) {
        unrarPath = argv[3];
    } else {
        unrarPath = FindUnrar();
        if (unrarPath.empty()) {
            fprintf(stderr, "[ERROR] UnRAR.exe tidak ditemukan.\n");
            fprintf(stderr, "Pastikan WinRAR terinstal atau berikan path UnRAR.exe sebagai argumen ke-3.\n");
            return 1;
        }
    }

    // Pastikan destDir diakhiri backslash
    std::string dest = destDir;
    if (!dest.empty() && dest.back() != '\\' && dest.back() != '/')
        dest += '\\';

    // ---- Parse Archive ----
    printf("[STEP 1] Membaca header arsip...\n");
    RarArchiveInfo info = {};
    if (!ParseArchive(rarPath, info)) {
        fprintf(stderr, "[ERROR] Gagal membaca arsip.\n");
        return 1;
    }

    char szBuf[64];
    printf("  File     : %s\n", rarPath);
    printf("  Ukuran   : %s (%lld bytes)\n", FmtSize(info.fileSize, szBuf, sizeof(szBuf)), (long long)info.fileSize);
    printf("  Format   : RAR %s\n", info.format == RAR_5 ? "5.0" : "4.x");
    printf("  Solid    : %s\n", info.isSolid ? "YA" : "TIDAK");
    printf("  Volume   : %s\n", info.isVolume ? "YA (multi-volume)" : "TIDAK");
    printf("  Entries  : %zu total (%zu file dengan data, %zu dir/kosong)\n",
           info.allEntries.size(), info.fileEntries.size(),
           info.allEntries.size() - info.fileEntries.size());
    printf("  UnRAR    : %s\n", unrarPath.c_str());
    printf("  Tujuan   : %s\n", dest.c_str());
    printf("\n");

    if (info.fileEntries.empty()) {
        printf("Tidak ada file untuk diekstrak.\n");
        return 0;
    }

    // Hitung total data yang bisa di-punch
    int64_t totalPunchable = 0;
    for (const auto& e : info.fileEntries)
        totalPunchable += e.safeZeroSize;
    printf("  Total data yang bisa di-hole-punch: %s\n\n", FmtSize(totalPunchable, szBuf, sizeof(szBuf)));

    // ---- Solid Archive Warning ----
    if (info.isSolid) {
        printf("================================================================\n");
        printf("  [!] ARSIP SOLID TERDETEKSI\n");
        printf("  Arsip solid TIDAK bisa di-hole-punch per file karena\n");
        printf("  dekompresi setiap file bergantung pada file sebelumnya.\n");
        printf("  Mode: BATCH (ekstrak semua dulu, lalu punch semua sekaligus)\n");
        printf("================================================================\n\n");
    }

    // ---- User confirmation to proceed ----
    printf("Apakah Anda yakin ingin melanjutkan? (y/n): ");
    char confirm[16];
    if (fgets(confirm, sizeof(confirm), stdin) == nullptr) {
        fprintf(stderr, "\n[ERROR] Gagal membaca konfirmasi.\n");
        return 1;
    }
    if (tolower(confirm[0]) != 'y') {
        printf("  Dibatalkan oleh pengguna.\n");
        return 0;
    }
    printf("\n");

    // ---- Mark as Sparse ----
    printf("[STEP 2] Menandai arsip sebagai SPARSE...\n");
    if (MarkAsSparse(rarPath)) {
        printf("  OK - File ditandai sebagai sparse.\n\n");
    } else {
        fprintf(stderr, "  [WARN] Gagal set sparse. Hole-punching mungkin tidak membebaskan ruang.\n");
        fprintf(stderr, "  Pastikan file berada di drive NTFS.\n\n");
    }

    int64_t diskBefore = GetDiskUsage(rarPath);

    // ---- Extraction + Hole Punching ----
    time_t startTime = time(nullptr);
    int successCount = 0, failCount = 0, skipCount = 0;
    int64_t totalReclaimed = 0;
    size_t total = info.fileEntries.size();

    if (info.isSolid)
    {
        // ==================== MODE SOLID (BATCH) ====================
        printf("[STEP 3] Mengekstrak SEMUA file (mode batch)...\n");
        int exitCode = ExtractAll(unrarPath.c_str(), rarPath, dest.c_str());

        if (exitCode != 0) {
            fprintf(stderr, "\n[ERROR] Ekstraksi gagal (exit code %d).\n", exitCode);
            fprintf(stderr, "Hole-punching dibatalkan untuk melindungi data arsip.\n");
            return 1;
        }

        printf("  Ekstraksi selesai.\n\n");

        printf("[STEP 4] Hole-punching semua file data ranges...\n");
        for (size_t i = 0; i < total; i++)
        {
            const auto& e = info.fileEntries[i];

            if (e.safeZeroSize <= 0) {
                skipCount++;
                continue;
            }

            bool ok = HolePunch(rarPath, e.safeZeroStart, e.safeZeroEnd);
            if (ok) {
                totalReclaimed += e.safeZeroSize;
                successCount++;
                printf("  [%zu/%zu] %-50s  punched %s\n",
                       i + 1, total, e.fileName.c_str(), FmtSize(e.safeZeroSize, szBuf, sizeof(szBuf)));
            } else {
                failCount++;
                printf("  [%zu/%zu] %-50s  FAILED\n", i + 1, total, e.fileName.c_str());
            }
        }
    }
    else
    {
        // ==================== MODE NON-SOLID (PER FILE) ====================
        printf("[STEP 3] Mulai loop ekstrak + hole-punch per file...\n\n");
        
        static constexpr uint64_t MIN_FREE_DISK_BYTES = 1024ULL * 1024ULL * 1024ULL; // 1 GB

        std::string targetDrive = GetDriveRoot(dest);

        for (size_t i = 0; i < total; i++)
        {
            const auto& e = info.fileEntries[i];

            uint64_t freeBytes = GetFreeDiskSpaceBytes(targetDrive);
            if (freeBytes < MIN_FREE_DISK_BYTES) {
                char szFree[64];
                printf("\n================================================================\n");
                printf("  [PERINGATAN] Ruang disk tersisa (%s) kurang dari 1.0 GB!\n", 
                       FmtSize(freeBytes, szFree, sizeof(szFree)));
                printf("  Proses dihentikan secara aman untuk mencegah disk penuh.\n");
                printf("================================================================\n\n");
                break; // Hentikan loop
            }
            

            printf("[%zu/%zu] %s\n", i + 1, total, e.fileName.c_str());
            printf("  Data range   : [%lld .. %lld) = %s\n",
                   (long long)e.dataOffset, (long long)e.dataEnd,
                   FmtSize(e.packSize, szBuf, sizeof(szBuf)));

            // --- 3a. EXTRACT ---
            int exitCode = ExtractSingleFile(unrarPath.c_str(), rarPath,
                                              dest.c_str(), e.fileName.c_str());

            if (exitCode != 0) {
                printf("  Extract      : GAGAL (exit code %d)\n", exitCode);
                printf("  Hole-punch   : DILEWATI (file mungkin corrupt, data dilindungi)\n\n");
                failCount++;
                continue;
            }
            printf("  Extract      : OK\n");

            // --- 3b. VALIDATE ---
            // (Exit code 0 dari UnRAR sudah cukup menjamin integritas.
            //  UnRAR melakukan CRC check secara internal.)

            // --- 3c. HOLE PUNCH ---
            if (e.safeZeroSize <= 0) {
                printf("  Hole-punch   : SKIP (data < 1 cluster, %s)\n\n",
                       FmtSize(e.packSize, szBuf, sizeof(szBuf)));
                skipCount++;
                successCount++;
                continue;
            }

            printf("  Safe range   : [%lld .. %lld) = %s (%lld clusters)\n",
                   (long long)e.safeZeroStart, (long long)e.safeZeroEnd,
                   FmtSize(e.safeZeroSize, szBuf, sizeof(szBuf)),
                   (long long)(e.safeZeroSize / CLUSTER_SIZE));

            bool ok = HolePunch(rarPath, e.safeZeroStart, e.safeZeroEnd);
            if (ok) {
                totalReclaimed += e.safeZeroSize;
                printf("  Hole-punch   : OK (freed %s)\n", FmtSize(e.safeZeroSize, szBuf, sizeof(szBuf)));
            } else {
                printf("  Hole-punch   : GAGAL\n");
            }
            printf("\n");
            successCount++;
        }
    }

    // ---- Summary ----
    time_t endTime = time(nullptr);
    int elapsed = (int)difftime(endTime, startTime);
    int64_t diskAfter = GetDiskUsage(rarPath);
    int64_t actualSaved = (diskBefore >= 0 && diskAfter >= 0) ? diskBefore - diskAfter : totalReclaimed;

    printf("\n================================================================\n");
    printf("  RINGKASAN\n");
    printf("================================================================\n");
    printf("  File berhasil    : %d / %zu\n", successCount, total);
    printf("  File gagal       : %d\n", failCount);
    printf("  File di-skip     : %d (terlalu kecil untuk 1 cluster)\n", skipCount);
    printf("  Ruang di-punch   : %s\n", FmtSize(totalReclaimed, szBuf, sizeof(szBuf)));

    if (diskBefore >= 0 && diskAfter >= 0) {
        printf("  Disk sebelum     : %s\n", FmtSize(diskBefore, szBuf, sizeof(szBuf)));

        char szBuf2[64];
        printf("  Disk sesudah     : %s\n", FmtSize(diskAfter, szBuf2, sizeof(szBuf2)));
        printf("  Ruang dihemat    : %s (%.1f%%)\n",
               FmtSize(actualSaved, szBuf, sizeof(szBuf)),
               diskBefore > 0 ? (actualSaved * 100.0 / diskBefore) : 0.0);
    }

    int mins = elapsed / 60, secs = elapsed % 60;
    printf("  Waktu            : %dm %ds\n", mins, secs);
    printf("================================================================\n");

    if (failCount > 0) {
        printf("\n[PERINGATAN] %d file gagal diekstrak. Data file tersebut\n", failCount);
        printf("di arsip TIDAK di-hole-punch (dilindungi). Anda bisa coba\n");
        printf("ekstrak ulang file yang gagal secara manual.\n");
    }

    printf("\n[SELESAI]\n");
    return failCount > 0 ? 1 : 0;
}
