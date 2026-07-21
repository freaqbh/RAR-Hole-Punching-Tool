/**
 * rar_header_reader.cpp
 *
 * Program C++ mandiri untuk membaca semua header file di dalam arsip RAR.
 * Mendukung RAR 4.x (signature 1.5) dan RAR 5.0.
 *
 * Untuk setiap file entry, program menampilkan:
 *   - Nama file
 *   - Offset header di dalam arsip (posisi byte)
 *   - Ukuran header
 *   - Ukuran data terkompresi (PackSize)
 *   - Ukuran asli (UnpSize)
 *   - Offset awal data terkompresi
 *   - Offset akhir data terkompresi
 *   - CRC32 (jika tersedia)
 *   - Method kompresi
 *   - Apakah file split (multi-volume)
 *   - Apakah file terenkripsi
 *   - Apakah directory
 *
 * Informasi ini KRUSIAL untuk hole-punching:
 *   Setelah file diekstrak, kita tahu PERSIS range byte [DataOffset, DataOffset+PackSize)
 *   yang bisa di-zero dengan FSCTL_SET_ZERO_DATA (aligned ke 4KB cluster tentunya).
 *
 * Kompilasi (MinGW g++):
 *   g++ -o rar_header_reader.exe rar_header_reader.cpp -static
 *
 * Kompilasi (MSVC):
 *   cl /EHsc /W4 rar_header_reader.cpp
 *
 * Penggunaan:
 *   rar_header_reader.exe <file.rar>
 */

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>

// Compatibility: MinGW uses ftello64/fseeko64, MSVC uses _ftelli64/_fseeki64
#ifdef __MINGW32__
  #define _ftelli64 ftello64
  #define _fseeki64 fseeko64
#endif

// ============================================================================
// Konstanta Format RAR
// ============================================================================

// RAR 4.x (format 1.5) signature: 52 61 72 21 1A 07 00
static const uint8_t RAR4_SIGNATURE[] = { 0x52, 0x61, 0x72, 0x21, 0x1A, 0x07, 0x00 };
static constexpr size_t RAR4_SIG_SIZE = 7;

// RAR 5.0 signature: 52 61 72 21 1A 07 01 00
static const uint8_t RAR5_SIGNATURE[] = { 0x52, 0x61, 0x72, 0x21, 0x1A, 0x07, 0x01, 0x00 };
static constexpr size_t RAR5_SIG_SIZE = 8;

// RAR 4.x header types
static constexpr uint8_t HEAD3_MARK     = 0x72;
static constexpr uint8_t HEAD3_MAIN     = 0x73;
static constexpr uint8_t HEAD3_FILE     = 0x74;
static constexpr uint8_t HEAD3_CMT      = 0x75;
static constexpr uint8_t HEAD3_AV       = 0x76;
static constexpr uint8_t HEAD3_OLDSERV  = 0x77;
static constexpr uint8_t HEAD3_PROTECT  = 0x78;
static constexpr uint8_t HEAD3_SIGN     = 0x79;
static constexpr uint8_t HEAD3_SERVICE  = 0x7A;
static constexpr uint8_t HEAD3_ENDARC   = 0x7B;

// RAR 4.x header flags
static constexpr uint16_t LHD_SPLIT_BEFORE = 0x0001;
static constexpr uint16_t LHD_SPLIT_AFTER  = 0x0002;
static constexpr uint16_t LHD_PASSWORD     = 0x0004;
static constexpr uint16_t LHD_LARGE        = 0x0100;
static constexpr uint16_t LHD_UNICODE      = 0x0200;
static constexpr uint16_t LHD_WINDOWMASK   = 0x00E0;
static constexpr uint16_t LHD_DIRECTORY    = 0x00E0;
static constexpr uint16_t LONG_BLOCK        = 0x8000;

// RAR 5.0 header types
static constexpr uint64_t HEAD5_MAIN    = 0x01;
static constexpr uint64_t HEAD5_FILE    = 0x02;
static constexpr uint64_t HEAD5_SERVICE = 0x03;
static constexpr uint64_t HEAD5_CRYPT   = 0x04;
static constexpr uint64_t HEAD5_ENDARC  = 0x05;

// RAR 5.0 block flags
static constexpr uint64_t HFL_EXTRA       = 0x0001;
static constexpr uint64_t HFL_DATA        = 0x0002;
static constexpr uint64_t HFL_SPLITBEFORE = 0x0008;
static constexpr uint64_t HFL_SPLITAFTER  = 0x0010;

// RAR 5.0 file flags
static constexpr uint64_t FHFL_DIRECTORY  = 0x0001;
static constexpr uint64_t FHFL_CRC32      = 0x0004;
static constexpr uint64_t FHFL_UNPUNKNOWN = 0x0008;

// ============================================================================
// Cluster Alignment (4KB) — sama seperti create_sparse_dummy.cpp
// ============================================================================

static constexpr int64_t CLUSTER_SIZE = 4096;

static inline int64_t AlignDown(int64_t value, int64_t alignment)
{
    return value & ~(alignment - 1);
}

static inline int64_t AlignUp(int64_t value, int64_t alignment)
{
    return (value + alignment - 1) & ~(alignment - 1);
}

// ============================================================================
// Struktur untuk menyimpan info file entry
// ============================================================================

struct RarFileEntry
{
    int          index;           // Nomor urut (1-based)
    std::string  fileName;       // Nama file (UTF-8)
    int64_t      headerOffset;   // Offset header di arsip
    uint32_t     headerSize;     // Ukuran header
    int64_t      packSize;       // Ukuran data terkompresi
    int64_t      unpSize;        // Ukuran asli
    int64_t      dataOffset;     // Offset awal data terkompresi di arsip
    int64_t      dataEnd;        // Offset akhir data = dataOffset + packSize
    uint32_t     crc32;          // CRC32 file
    bool         hasCRC;         // Apakah CRC tersedia
    uint8_t      method;         // Metode kompresi
    bool         isDir;          // Apakah directory
    bool         isEncrypted;    // Apakah terenkripsi
    bool         splitBefore;    // Split dari volume sebelumnya
    bool         splitAfter;     // Lanjut ke volume berikutnya

    // Computed: safe range untuk hole-punching (cluster-aligned)
    int64_t      safeZeroStart;  // AlignUp(dataOffset)
    int64_t      safeZeroEnd;    // AlignDown(dataEnd)
    int64_t      safeZeroSize;   // safeZeroEnd - safeZeroStart (bisa 0 atau negatif)
};

// ============================================================================
// Helper: Baca little-endian dari buffer
// ============================================================================

static inline uint16_t ReadLE16(const uint8_t* p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t ReadLE32(const uint8_t* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// ============================================================================
// Helper: Baca RAR5 vint (variable-length integer)
// Setiap byte: bit 0-6 = data, bit 7 = ada byte lanjutan
// ============================================================================

static uint64_t ReadVInt(FILE* f, int* bytesRead)
{
    uint64_t result = 0;
    int shift = 0;
    *bytesRead = 0;

    for (int i = 0; i < 10; i++) // max 10 bytes untuk 64-bit
    {
        int ch = fgetc(f);
        if (ch == EOF)
            return 0;
        (*bytesRead)++;

        result |= (uint64_t)(ch & 0x7F) << shift;
        if ((ch & 0x80) == 0)
            return result;  // Bit lanjutan tidak di-set, selesai
        shift += 7;
    }
    return result;
}

// Baca vint dari buffer
static uint64_t ReadVIntBuf(const uint8_t* data, size_t dataSize, size_t* pos)
{
    uint64_t result = 0;
    int shift = 0;

    for (int i = 0; i < 10 && *pos < dataSize; i++)
    {
        uint8_t b = data[(*pos)++];
        result |= (uint64_t)(b & 0x7F) << shift;
        if ((b & 0x80) == 0)
            return result;
        shift += 7;
    }
    return 0;
}

// ============================================================================
// Decode RAR 4.x unicode filename
// Berdasarkan encname.cpp di source unrar
// ============================================================================

static std::string DecodeRAR4Unicode(const uint8_t* nameData, size_t nameSize)
{
    // Cari null terminator untuk nama ANSI
    size_t ansiLen = 0;
    while (ansiLen < nameSize && nameData[ansiLen] != 0)
        ansiLen++;

    // Jika tidak ada data unicode setelah null, kembalikan nama ANSI
    if (ansiLen + 1 >= nameSize)
    {
        return std::string(reinterpret_cast<const char*>(nameData), ansiLen);
    }

    // Untuk simplifikasi, kita ambil nama ANSI saja
    // (full unicode decoding memerlukan EncodeFileName::Decode yang kompleks)
    return std::string(reinterpret_cast<const char*>(nameData), ansiLen);
}

// ============================================================================
// Baca header RAR 4.x (format 1.5)
// ============================================================================

static bool ReadRAR4Headers(FILE* f, std::vector<RarFileEntry>& entries)
{
    // Skip signature (sudah diverifikasi)
    fseek(f, RAR4_SIG_SIZE, SEEK_SET);

    int fileIndex = 0;

    while (!feof(f))
    {
        int64_t blockPos = _ftelli64(f);

        // Baca short block header: 7 bytes minimum
        // [2 bytes CRC] [1 byte type] [2 bytes flags] [2 bytes size]
        uint8_t shortHdr[7];
        if (fread(shortHdr, 1, 7, f) != 7)
            break;

        // uint16_t headCRC  = ReadLE16(&shortHdr[0]);
        uint8_t  headType = shortHdr[2];
        uint16_t flags    = ReadLE16(&shortHdr[3]);
        uint16_t headSize = ReadLE16(&shortHdr[5]);

        if (headSize < 7)
        {
            fprintf(stderr, "[WARN] Header size terlalu kecil (%u) di offset %lld\n",
                    headSize, blockPos);
            break;
        }

        // Baca sisa header
        size_t remainSize = headSize - 7;
        std::vector<uint8_t> headerData(remainSize);
        if (remainSize > 0 && fread(headerData.data(), 1, remainSize, f) != remainSize)
            break;

        // Hitung ukuran data setelah header (untuk LONG_BLOCK atau file block)
        int64_t dataSize = 0;

        if (headType == HEAD3_FILE || headType == HEAD3_SERVICE)
        {
            // File/Service header format (setelah short block):
            // [4 bytes PackSize] [4 bytes UnpSize] [1 byte HostOS]
            // [4 bytes CRC32] [4 bytes FileTime] [1 byte UnpVer]
            // [1 byte Method] [2 bytes NameSize] [4 bytes FileAttr]
            // Opsional jika LHD_LARGE: [4 bytes HighPackSize] [4 bytes HighUnpSize]
            // Diikuti nama file

            if (remainSize < 25) // Minimum field size
            {
                fprintf(stderr, "[WARN] File header terlalu pendek di offset %lld\n", blockPos);
                // Coba lompat ke block berikutnya
                if (flags & LONG_BLOCK)
                {
                    // Tidak bisa baca data size, skip
                }
                _fseeki64(f, blockPos + headSize, SEEK_SET);
                continue;
            }

            size_t pos = 0;
            uint32_t lowPackSize = ReadLE32(&headerData[pos]); pos += 4;
            uint32_t lowUnpSize  = ReadLE32(&headerData[pos]); pos += 4;
            uint8_t  hostOS      = headerData[pos]; pos += 1;
            (void)hostOS;
            uint32_t fileCRC     = ReadLE32(&headerData[pos]); pos += 4;
            // uint32_t fileTime = ReadLE32(&headerData[pos]);
            pos += 4;
            uint8_t  unpVer      = headerData[pos]; pos += 1;
            (void)unpVer;
            uint8_t  method      = headerData[pos]; pos += 1;
            uint16_t nameSize    = ReadLE16(&headerData[pos]); pos += 2;
            // uint32_t fileAttr = ReadLE32(&headerData[pos]);
            pos += 4;

            uint32_t highPackSize = 0, highUnpSize = 0;
            if (flags & LHD_LARGE)
            {
                if (pos + 8 <= remainSize)
                {
                    highPackSize = ReadLE32(&headerData[pos]); pos += 4;
                    highUnpSize  = ReadLE32(&headerData[pos]); pos += 4;
                }
            }

            int64_t packSize = ((int64_t)highPackSize << 32) | lowPackSize;
            int64_t unpSize  = ((int64_t)highUnpSize << 32) | lowUnpSize;
            dataSize = packSize;

            // Baca nama file
            std::string fileName;
            if (pos + nameSize <= remainSize)
            {
                if (flags & LHD_UNICODE)
                {
                    fileName = DecodeRAR4Unicode(&headerData[pos], nameSize);
                }
                else
                {
                    fileName = std::string(reinterpret_cast<const char*>(&headerData[pos]), nameSize);
                }
            }
            else
            {
                fileName = "<nama tidak terbaca>";
            }

            bool isDir = (flags & LHD_WINDOWMASK) == LHD_DIRECTORY;

            // Offset data terkompresi = tepat setelah header
            int64_t dataOffset = blockPos + headSize;
            int64_t dataEnd    = dataOffset + packSize;

            // Hitung safe zero range (cluster-aligned)
            int64_t safeStart = AlignUp(dataOffset, CLUSTER_SIZE);
            int64_t safeEnd   = AlignDown(dataEnd, CLUSTER_SIZE);

            RarFileEntry entry = {};
            entry.index        = ++fileIndex;
            entry.fileName     = fileName;
            entry.headerOffset = blockPos;
            entry.headerSize   = headSize;
            entry.packSize     = packSize;
            entry.unpSize      = unpSize;
            entry.dataOffset   = dataOffset;
            entry.dataEnd      = dataEnd;
            entry.crc32        = fileCRC;
            entry.hasCRC       = true;
            entry.method       = method >= 0x30 ? method - 0x30 : method;
            entry.isDir        = isDir;
            entry.isEncrypted  = (flags & LHD_PASSWORD) != 0;
            entry.splitBefore  = (flags & LHD_SPLIT_BEFORE) != 0;
            entry.splitAfter   = (flags & LHD_SPLIT_AFTER) != 0;
            entry.safeZeroStart = safeStart;
            entry.safeZeroEnd   = safeEnd;
            entry.safeZeroSize  = (safeEnd > safeStart) ? safeEnd - safeStart : 0;

            if (headType == HEAD3_FILE) // Hanya tambahkan file entries, bukan service
                entries.push_back(entry);
        }
        else if (flags & LONG_BLOCK)
        {
            // Block dengan data tambahan
            if (remainSize >= 4)
                dataSize = ReadLE32(&headerData[0]);
        }

        if (headType == HEAD3_ENDARC)
            break;

        // Lompat ke block berikutnya
        int64_t nextPos = blockPos + headSize + dataSize;
        _fseeki64(f, nextPos, SEEK_SET);
    }

    return true;
}

// ============================================================================
// Baca header RAR 5.0
// ============================================================================

static bool ReadRAR5Headers(FILE* f, std::vector<RarFileEntry>& entries)
{
    // Skip signature (sudah diverifikasi)
    fseek(f, RAR5_SIG_SIZE, SEEK_SET);

    int fileIndex = 0;

    while (!feof(f))
    {
        int64_t blockPos = _ftelli64(f);

        // Baca CRC32 (4 bytes)
        uint8_t crcBuf[4];
        if (fread(crcBuf, 1, 4, f) != 4)
            break;
        // uint32_t headerCRC = ReadLE32(crcBuf);

        // Baca header size (vint)
        int vbytes = 0;
        uint64_t headerSize = ReadVInt(f, &vbytes);
        if (headerSize == 0 || vbytes == 0)
            break;

        uint32_t headerFieldStart = 4 + vbytes; // Bytes sudah dibaca sebelum body

        // Baca seluruh header body
        if (headerSize > 2 * 1024 * 1024) // Sanity check: max 2MB
        {
            fprintf(stderr, "[WARN] Header size terlalu besar (%llu) di offset %lld\n",
                    (unsigned long long)headerSize, blockPos);
            break;
        }

        std::vector<uint8_t> headerData((size_t)headerSize);

        // Kita mungkin sudah membaca sebagian dari headerSize lewat vint reads,
        // tapi sebenarnya headerSize adalah sisa SETELAH CRC+size fields.
        // Mari baca ulang: setelah CRC(4) dan vint-size, sisa = headerSize - (sudah dibaca dari body)
        // Berdasarkan source unrar: HeaderSize = 4 + SizeBytes + BlockSize
        // Tapi BlockSize di-read lewat GetV, jadi sisa = BlockSize - (data sudah dibaca)
        // Kita simplifikasi: baca sisa body
        size_t bodyAlreadyRead = 0; // kita belum baca body apapun
        size_t bodyToRead = (size_t)headerSize;

        // Adjust: vint bytes dari size field bisa overlap dengan body
        // Dalam format RAR5: total header = CRC(4) + vint(headerSize) + body(headerSize)
        // Jadi kita perlu baca headerSize bytes sebagai body
        // Tapi wait - di source unrar, SizeToRead = BlockSize - (FirstReadSize - SizeBytes - 4)
        // FirstReadSize = 7, jadi SizeToRead = BlockSize - (7 - SizeBytes - 4) = BlockSize - 3 + SizeBytes
        // Ini rumit. Mari kita ikuti pendekatan yang lebih sederhana:

        // Sebenarnya di RAR5:
        //   [4 byte CRC32] [vint HeaderSize] [body sebesar HeaderSize bytes - (bytes setelah CRC+vint yang sudah termasuk)]
        // Tapi menurut source code unrar, BlockSize = jumlah byte setelah CRC dan vint-size itu sendiri
        // Sisa yang perlu dibaca = BlockSize - yang sudah kita baca dari body

        // Kita sudah di posisi tepat setelah CRC + vint(headerSize).
        // Body size = headerSize - (sudah terbaca). Nah, sebenarnya kita belum baca body.
        // headerSize di sini = BlockSize dari format, yaitu ukuran body.
        // Total header = 4 + vbytes + headerSize

        size_t totalHeaderSize = 4 + vbytes + (size_t)headerSize;

        // Baca body
        if (fread(headerData.data(), 1, bodyToRead, f) != bodyToRead)
            break;

        // Parse body
        size_t pos = 0;
        uint64_t headerType = ReadVIntBuf(headerData.data(), headerData.size(), &pos);
        uint64_t blockFlags = ReadVIntBuf(headerData.data(), headerData.size(), &pos);

        uint64_t extraSize = 0;
        if (blockFlags & HFL_EXTRA)
            extraSize = ReadVIntBuf(headerData.data(), headerData.size(), &pos);

        uint64_t dataSize = 0;
        if (blockFlags & HFL_DATA)
            dataSize = ReadVIntBuf(headerData.data(), headerData.size(), &pos);

        if (headerType == HEAD5_FILE || headerType == HEAD5_SERVICE)
        {
            // File header fields:
            // [vint FileFlags] [vint UnpSize] [vint Attributes]
            // Opsional: [4 bytes mtime jika FHFL_UTIME]
            // Opsional: [4 bytes CRC32 jika FHFL_CRC32]
            // [vint CompInfo] [vint HostOS] [vint NameLength]
            // [NameLength bytes FileName]

            uint64_t fileFlags  = ReadVIntBuf(headerData.data(), headerData.size(), &pos);
            uint64_t unpSize    = ReadVIntBuf(headerData.data(), headerData.size(), &pos);
            /*uint64_t fileAttr=*/ ReadVIntBuf(headerData.data(), headerData.size(), &pos);

            uint32_t mtime = 0;
            if (fileFlags & 0x0002) // FHFL_UTIME
            {
                if (pos + 4 <= headerData.size())
                {
                    mtime = ReadLE32(&headerData[pos]);
                    pos += 4;
                }
            }
            (void)mtime;

            uint32_t fileCRC = 0;
            bool hasCRC = false;
            if (fileFlags & FHFL_CRC32)
            {
                if (pos + 4 <= headerData.size())
                {
                    fileCRC = ReadLE32(&headerData[pos]);
                    pos += 4;
                    hasCRC = true;
                }
            }

            uint64_t compInfo = ReadVIntBuf(headerData.data(), headerData.size(), &pos);
            /*uint64_t hostOS=*/  ReadVIntBuf(headerData.data(), headerData.size(), &pos);
            uint64_t nameLen  = ReadVIntBuf(headerData.data(), headerData.size(), &pos);

            std::string fileName;
            if (pos + nameLen <= headerData.size())
            {
                fileName = std::string(reinterpret_cast<const char*>(&headerData[pos]), (size_t)nameLen);
                pos += (size_t)nameLen;
            }
            else
            {
                fileName = "<nama tidak terbaca>";
            }

            uint8_t method = (compInfo >> 7) & 7;
            bool isDir = (fileFlags & FHFL_DIRECTORY) != 0;
            bool unknownUnpSize = (fileFlags & FHFL_UNPUNKNOWN) != 0;
            if (unknownUnpSize)
                unpSize = -1;

            // Data offset = tepat setelah seluruh header
            int64_t dataOffset = blockPos + (int64_t)totalHeaderSize;
            int64_t dataEnd    = dataOffset + (int64_t)dataSize;

            // Hitung safe zero range
            int64_t safeStart = AlignUp(dataOffset, CLUSTER_SIZE);
            int64_t safeEnd   = AlignDown(dataEnd, CLUSTER_SIZE);

            RarFileEntry entry = {};
            entry.index         = ++fileIndex;
            entry.fileName      = fileName;
            entry.headerOffset  = blockPos;
            entry.headerSize    = (uint32_t)totalHeaderSize;
            entry.packSize      = (int64_t)dataSize;
            entry.unpSize       = (int64_t)unpSize;
            entry.dataOffset    = dataOffset;
            entry.dataEnd       = dataEnd;
            entry.crc32         = fileCRC;
            entry.hasCRC        = hasCRC;
            entry.method        = method;
            entry.isDir         = isDir;
            entry.isEncrypted   = false; // Simplified; encryption info is in extra fields
            entry.splitBefore   = (blockFlags & HFL_SPLITBEFORE) != 0;
            entry.splitAfter    = (blockFlags & HFL_SPLITAFTER) != 0;
            entry.safeZeroStart = safeStart;
            entry.safeZeroEnd   = safeEnd;
            entry.safeZeroSize  = (safeEnd > safeStart) ? safeEnd - safeStart : 0;

            if (headerType == HEAD5_FILE)
                entries.push_back(entry);
        }

        if (headerType == HEAD5_ENDARC)
            break;

        // Lompat ke block berikutnya: header + data
        int64_t nextPos = blockPos + (int64_t)totalHeaderSize + (int64_t)dataSize;
        _fseeki64(f, nextPos, SEEK_SET);
    }

    return true;
}

// ============================================================================
// Deteksi format RAR
// ============================================================================

enum RarFormat { RAR_UNKNOWN, RAR_4, RAR_5 };

static RarFormat DetectFormat(FILE* f)
{
    uint8_t sig[8];
    if (fread(sig, 1, 8, f) < 7)
        return RAR_UNKNOWN;

    if (memcmp(sig, RAR5_SIGNATURE, RAR5_SIG_SIZE) == 0)
        return RAR_5;
    if (memcmp(sig, RAR4_SIGNATURE, RAR4_SIG_SIZE) == 0)
        return RAR_4;

    return RAR_UNKNOWN;
}

// ============================================================================
// Format output helper
// ============================================================================

static const char* FormatSize(int64_t size, char* buf, size_t bufSize)
{
    if (size < 0)
    {
        snprintf(buf, bufSize, "unknown");
        return buf;
    }

    if (size < 1024)
        snprintf(buf, bufSize, "%lld B", (long long)size);
    else if (size < 1024 * 1024)
        snprintf(buf, bufSize, "%.1f KB", size / 1024.0);
    else if (size < 1024LL * 1024 * 1024)
        snprintf(buf, bufSize, "%.1f MB", size / (1024.0 * 1024.0));
    else
        snprintf(buf, bufSize, "%.2f GB", size / (1024.0 * 1024.0 * 1024.0));

    return buf;
}

// ============================================================================
// Main
// ============================================================================

int main(int argc, char* argv[])
{
    if (argc < 2)
    {
        printf("Penggunaan: %s <file.rar>\n\n", argv[0]);
        printf("Membaca header setiap file di dalam arsip RAR.\n");
        printf("Menampilkan offset dan ukuran data terkompresi untuk hole-punching.\n");
        return 1;
    }

    const char* rarPath = argv[1];
    FILE* f = fopen(rarPath, "rb");
    if (!f)
    {
        fprintf(stderr, "[ERROR] Tidak bisa membuka file: %s\n", rarPath);
        return 1;
    }

    // Deteksi format
    RarFormat format = DetectFormat(f);
    if (format == RAR_UNKNOWN)
    {
        fprintf(stderr, "[ERROR] File bukan arsip RAR yang valid: %s\n", rarPath);
        fclose(f);
        return 1;
    }

    // Dapatkan ukuran file
    _fseeki64(f, 0, SEEK_END);
    int64_t fileSize = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);

    printf("========================================================\n");
    printf("  RAR Header Reader - Analisis Struktur Internal\n");
    printf("========================================================\n\n");

    char sizeBuf[64];
    printf("File     : %s\n", rarPath);
    printf("Ukuran   : %lld bytes (%s)\n", (long long)fileSize, FormatSize(fileSize, sizeBuf, sizeof(sizeBuf)));
    printf("Format   : RAR %s\n", format == RAR_5 ? "5.0" : "4.x");
    printf("Cluster  : %lld bytes (4 KB)\n", (long long)CLUSTER_SIZE);
    printf("\n");

    // Baca headers
    std::vector<RarFileEntry> entries;
    bool ok = false;

    if (format == RAR_4)
        ok = ReadRAR4Headers(f, entries);
    else
        ok = ReadRAR5Headers(f, entries);

    fclose(f);

    if (!ok || entries.empty())
    {
        printf("Tidak ada file entry ditemukan dalam arsip.\n");
        return entries.empty() ? 0 : 1;
    }

    // Tampilkan hasil
    printf("Ditemukan %zu file entries:\n", entries.size());
    printf("========================================================\n\n");

    int64_t totalPackSize = 0;
    int64_t totalUnpSize = 0;
    int64_t totalSafeZero = 0;

    for (const auto& e : entries)
    {
        char packBuf[64], unpBuf[64], zeroBuf[64];

        printf("--- [%d] %s ---\n", e.index, e.fileName.c_str());
        printf("  Header Offset     : %lld (0x%llX)\n", (long long)e.headerOffset, (long long)e.headerOffset);
        printf("  Header Size       : %u bytes\n", e.headerSize);
        printf("  Pack Size         : %lld bytes (%s)\n", (long long)e.packSize, FormatSize(e.packSize, packBuf, sizeof(packBuf)));
        printf("  Unp Size          : %lld bytes (%s)\n", (long long)e.unpSize, FormatSize(e.unpSize, unpBuf, sizeof(unpBuf)));
        printf("  Data Range        : [%lld, %lld)  ← byte range di arsip\n",
               (long long)e.dataOffset, (long long)e.dataEnd);
        printf("  CRC32             : %s\n", e.hasCRC ? (sprintf(packBuf, "0x%08X", e.crc32), packBuf) : "N/A");
        printf("  Method            : %u %s\n", e.method, e.method == 0 ? "(stored/uncompressed)" : "(compressed)");
        printf("  Flags             : %s%s%s%s\n",
               e.isDir ? "[DIR] " : "",
               e.isEncrypted ? "[ENCRYPTED] " : "",
               e.splitBefore ? "[SPLIT_BEFORE] " : "",
               e.splitAfter ? "[SPLIT_AFTER] " : "");

        // Informasi hole-punching
        printf("  ---- Hole Punching Info (4KB aligned) ----\n");
        printf("  Safe Zero Start   : %lld (0x%llX)  ← AlignUp(%lld)\n",
               (long long)e.safeZeroStart, (long long)e.safeZeroStart, (long long)e.dataOffset);
        printf("  Safe Zero End     : %lld (0x%llX)  ← AlignDown(%lld)\n",
               (long long)e.safeZeroEnd, (long long)e.safeZeroEnd, (long long)e.dataEnd);

        if (e.safeZeroSize > 0)
        {
            printf("  Safe Zero Size    : %lld bytes (%s) ✓\n",
                   (long long)e.safeZeroSize, FormatSize(e.safeZeroSize, zeroBuf, sizeof(zeroBuf)));
            printf("  Clusters to free  : %lld\n", (long long)(e.safeZeroSize / CLUSTER_SIZE));
        }
        else
        {
            printf("  Safe Zero Size    : 0 bytes ✗ (terlalu kecil untuk 1 cluster)\n");
        }
        printf("\n");

        totalPackSize += e.packSize;
        if (e.unpSize > 0)
            totalUnpSize += e.unpSize;
        totalSafeZero += e.safeZeroSize;
    }

    // Ringkasan
    char totPackBuf[64], totUnpBuf[64], totZeroBuf[64];
    printf("========================================================\n");
    printf("  RINGKASAN\n");
    printf("========================================================\n");
    printf("  Total file entries    : %zu\n", entries.size());
    printf("  Total packed size     : %lld bytes (%s)\n",
           (long long)totalPackSize, FormatSize(totalPackSize, totPackBuf, sizeof(totPackBuf)));
    printf("  Total unpacked size   : %lld bytes (%s)\n",
           (long long)totalUnpSize, FormatSize(totalUnpSize, totUnpBuf, sizeof(totUnpBuf)));
    printf("  Total safe zero size  : %lld bytes (%s)\n",
           (long long)totalSafeZero, FormatSize(totalSafeZero, totZeroBuf, sizeof(totZeroBuf)));
    printf("  Archive overhead      : %lld bytes (%s)\n",
           (long long)(fileSize - totalPackSize),
           FormatSize(fileSize - totalPackSize, totPackBuf, sizeof(totPackBuf)));
    printf("  Zero efficiency       : %.1f%% of packed data can be safely zeroed\n",
           totalPackSize > 0 ? (totalSafeZero * 100.0 / totalPackSize) : 0.0);
    printf("\n");

    // Tampilkan data dalam format yang mudah di-copy untuk program hole-punching
    printf("========================================================\n");
    printf("  DATA UNTUK HOLE-PUNCHING (copy-paste ready)\n");
    printf("========================================================\n");
    printf("  Format: index | fileName | safeStart | safeEnd | safeSize\n\n");

    for (const auto& e : entries)
    {
        if (e.safeZeroSize > 0)
        {
            printf("  %3d | %-40s | %12lld | %12lld | %12lld\n",
                   e.index, e.fileName.c_str(),
                   (long long)e.safeZeroStart, (long long)e.safeZeroEnd,
                   (long long)e.safeZeroSize);
        }
    }

    printf("\n[SELESAI]\n");
    return 0;
}
