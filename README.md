# RAR Hole-Punching Tool

**Ekstrak file RAR sambil membebaskan ruang disk secara bertahap menggunakan NTFS Sparse File.**

Teknik ini memanfaatkan fitur NTFS `FSCTL_SET_ZERO_DATA` untuk "melubangi" (hole-punch) bagian data terkompresi di arsip RAR yang sudah berhasil diekstrak, sehingga OS bisa mendealokasi cluster fisik dan mengembalikan ruang disk — **tanpa menghapus file RAR**.

```
Sebelum:  [HEADER][████ DATA FILE A ████][HEADER][████ DATA FILE B ████]  → 555 MB on disk
Sesudah:  [HEADER][░░░░░ SPARSE ░░░░░░][HEADER][░░░░░ SPARSE ░░░░░░░]  → 7.6 MB on disk
                   ↑ cluster didealokasi                ↑ cluster didealokasi
```

---

## Daftar Isi

- [Konsep Utama](#konsep-utama)
- [Persyaratan Sistem](#persyaratan-sistem)
- [Struktur Project](#struktur-project)
- [Kompilasi](#kompilasi)
- [Program 1: rar_extract_holepunch](#program-1-rar_extract_holepunch)
- [Program 2: rar_header_reader](#program-2-rar_header_reader)
- [Program 3: rar_holepunch_test](#program-3-rar_holepunch_test)
- [Program 4: create_sparse_dummy](#program-4-create_sparse_dummy)
- [Cara Kerja Teknis](#cara-kerja-teknis)
- [Cluster Alignment 4KB](#cluster-alignment-4kb)
- [Format RAR yang Didukung](#format-rar-yang-didukung)
- [Penanganan Edge Case](#penanganan-edge-case)
- [Referensi API Windows](#referensi-api-windows)
- [Known Issues](#known-issues)

---

## Konsep Utama

### Masalah
Ketika mengekstrak file RAR berukuran besar (misalnya game 50 GB), Anda membutuhkan ruang disk untuk:
1. File RAR itu sendiri (50 GB)
2. File hasil ekstraksi (50 GB)

Total dibutuhkan **100 GB** ruang disk, padahal setelah ekstraksi selesai, file RAR tidak lagi dibutuhkan.

### Solusi: Hole-Punching
Daripada menunggu semua file selesai diekstrak baru menghapus RAR, tool ini:
1. Mengekstrak file **satu per satu**
2. Setelah setiap file berhasil diekstrak + divalidasi
3. **Melubangi** (hole-punch) bagian data terkompresi file tersebut di arsip RAR
4. NTFS langsung membebaskan cluster yang dilubangi → **ruang disk kembali instan**

Ini seperti "menggerogoti" arsip RAR dari dalam — file RAR tetap ada (header utuh), tapi ukuran fisiknya di disk menyusut seiring ekstraksi berjalan.

---

## Persyaratan Sistem

| Komponen | Kebutuhan |
|----------|-----------|
| **OS** | Windows 7 atau lebih baru |
| **Filesystem** | NTFS (FAT32/exFAT tidak mendukung sparse file) |
| **Compiler** | MinGW g++ atau MSVC cl.exe |
| **Extraction** | WinRAR / UnRAR.exe terinstal |
| **Disk** | Ruang cukup untuk arsip + 1 file terbesar di arsip |

---

## Struktur Project

```
hole_punching_rarFile/
├── rar_extract_holepunch.cpp   # Program utama (extract + hole-punch)
├── rar_extract_holepunch.exe   # Binary hasil kompilasi
├── rar_header_reader.cpp       # Tool analisis header RAR
├── rar_header_reader.exe       # Binary hasil kompilasi
├── rar_holepunch_test.cpp      # Tool verifikasi 3-layer
├── rar_holepunch_test.exe      # Binary hasil kompilasi
├── create_sparse_dummy.cpp     # Demo sparse file (untuk belajar)
└── unrar/                      # Source code UnRAR (referensi saja, tidak di-link)
```

> **Catatan:** Folder `unrar/` hanya digunakan sebagai referensi untuk memahami format RAR.
> Tidak ada file dari folder ini yang di-`#include` atau di-link. Semua program standalone.

---

## Kompilasi

### MinGW (g++)
```bash
g++ -o rar_extract_holepunch.exe rar_extract_holepunch.cpp -static
g++ -o rar_header_reader.exe rar_header_reader.cpp -static
g++ -o rar_holepunch_test.exe rar_holepunch_test.cpp -static
g++ -o create_sparse_dummy.exe create_sparse_dummy.cpp -static
```

### MSVC (cl.exe)
```bash
cl /EHsc /W4 rar_extract_holepunch.cpp
cl /EHsc /W4 rar_header_reader.cpp
cl /EHsc /W4 rar_holepunch_test.cpp
cl /EHsc /W4 create_sparse_dummy.cpp
```

### Catatan Kompatibilitas MinGW
Program menggunakan macro kompatibilitas untuk mengatasi perbedaan MinGW vs MSVC:

```cpp
// 64-bit file I/O
#ifdef __MINGW32__
  #define _ftelli64 ftello64
  #define _fseeki64 fseeko64
#endif

// Sparse file structures (tidak ada di header MinGW)
#ifndef FSCTL_SET_SPARSE
#define FSCTL_SET_SPARSE CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 49, ...)
#endif
```

---

## Program 1: rar_extract_holepunch

**Program utama** — ekstrak file RAR sambil hole-punch per file.

### Penggunaan
```bash
rar_extract_holepunch.exe <arsip.rar> <folder_tujuan> [path_unrar.exe]
```

### Contoh
```bash
# Auto-detect UnRAR.exe dari WinRAR
rar_extract_holepunch.exe Game.rar C:\Games\

# Specify UnRAR path manual
rar_extract_holepunch.exe Game.rar D:\Extract\ "C:\Program Files\WinRAR\UnRAR.exe"
```

### Alur Kerja

```
STEP 1: Parse header arsip RAR
         ├── Deteksi format (RAR 4.x / 5.0)
         ├── Baca daftar file + offset data
         ├── Deteksi arsip solid / multi-volume
         └── Hitung safe zero range (cluster-aligned)

STEP 2: Tandai arsip sebagai SPARSE (FSCTL_SET_SPARSE)
         └── Atribut ini persist setelah handle ditutup

STEP 3: Loop per file (mode non-solid):
         ┌─────────────────────────────────────────────┐
         │  [1/300] Game/textures/level1.pak            │
         │    Extract  → UnRAR.exe x -o+ -y ...        │
         │    Validate → Exit code 0? (CRC OK internal) │
         │    Punch    → FSCTL_SET_ZERO_DATA [aligned]  │
         │    Result   → Freed 45.2 MB ✓               │
         │                                              │
         │  [2/300] Game/audio/music.ogg                │
         │    Extract  → ...                            │
         │    ...                                       │
         └─────────────────────────────────────────────┘

SUMMARY: Disk sebelum 555 MB → sesudah 7.6 MB (98.6% hemat)
```

### Mode Operasi

| Mode | Kondisi | Cara Kerja |
|------|---------|------------|
| **Per-file** | Arsip non-solid | Extract A → validate → punch → Extract B → ... |
| **Batch** | Arsip solid | Extract ALL → validate → punch ALL sekaligus |

> **Arsip solid:** Dekompresi setiap file bergantung pada data file sebelumnya.
> Jika data file A di-zero, file B tidak bisa didekompresi.
> Oleh karena itu arsip solid diekstrak semua dulu, baru di-punch semua.

### Deteksi UnRAR Otomatis

Program mencari UnRAR.exe di:
1. `C:\Program Files\WinRAR\UnRAR.exe`
2. `C:\Program Files (x86)\WinRAR\UnRAR.exe`
3. `C:\Program Files\WinRAR\WinRAR.exe`
4. `C:\Program Files (x86)\WinRAR\WinRAR.exe`
5. System PATH (`SearchPathA`)

### Exit Codes UnRAR

| Code | Konstanta | Arti |
|------|-----------|------|
| 0 | RARX_SUCCESS | Sukses |
| 3 | RARX_CRC | File corrupt (CRC mismatch) |
| 6 | RARX_OPEN | Tidak bisa buka file |
| 9 | RARX_CREATE | Gagal buat file output |
| 10 | RARX_NOFILES | File tidak ditemukan di arsip |
| 11 | RARX_BADPWD | Password salah |

---

## Program 2: rar_header_reader

**Tool analisis** — baca dan tampilkan semua header file di dalam arsip RAR tanpa mengekstrak.

### Penggunaan
```bash
rar_header_reader.exe <arsip.rar>
```

### Output per File Entry
```
--- [1] PlagueInc/steam_api.dll ---
  Header Offset     : 1234 (0x4D2)
  Header Size       : 56 bytes
  Pack Size         : 1234567 bytes (1.2 MB)
  Unp Size          : 2345678 bytes (2.2 MB)
  Data Range        : [1290, 1235857)
  CRC32             : 0xABCDEF01
  Method            : 3 (normal compression)
  ---- Hole Punching Info (4KB aligned) ----
  Safe Zero Start   : 4096 (0x1000)   ← AlignUp(1290)
  Safe Zero End     : 1232896 (0x12D000) ← AlignDown(1235857)
  Safe Zero Size    : 1228800 bytes (1.2 MB)
  Clusters to free  : 300
```

### Kegunaan
- Inspeksi struktur internal arsip RAR
- Verifikasi offset dan range sebelum hole-punching
- Debug jika ada masalah dengan ekstraksi

---

## Program 3: rar_holepunch_test

**Tool verifikasi** — tes 3-layer untuk membuktikan hole-punching aman dan benar.

### Penggunaan
```bash
# Layer 1 + 2 saja
rar_holepunch_test.exe <punched.rar> <folder_holepunch>

# Full 3 layer (dengan referensi WinRAR)
rar_holepunch_test.exe <punched.rar> <folder_holepunch> <folder_referensi>
```

### Cara Test Lengkap
```bash
# 1. Ekstrak referensi dengan WinRAR biasa
UnRAR.exe x Game.rar C:\ref\

# 2. Jalankan hole-punch tool
rar_extract_holepunch.exe Game.rar C:\hp\

# 3. Jalankan verifikasi
rar_holepunch_test.exe Game.rar C:\hp\ C:\ref\
```

### 3 Layer Verifikasi

| Layer | Apa yang Diuji | Cara |
|-------|---------------|------|
| **Layer 1** | File terekstrak utuh? | CRC32 file di disk = CRC32 di header RAR |
| **Layer 2** | Region di-punch = nol? | Baca `[safeZeroStart, safeZeroEnd)` → semua 0x00. Re-parse header → masih valid |
| **Layer 3** | Identik dengan WinRAR? | CRC32 setiap file HP vs file referensi (opsional) |

> ⚠️ **Known Issue:** Layer 2 Part A memiliki bug saat membaca sparse file menggunakan C stdio (`fopen`/`fread`).
> Perlu dimigrasi ke Windows API (`CreateFile`/`ReadFile`) untuk pembacaan sparse region yang akurat.

---

## Program 4: create_sparse_dummy

**Demo/pembelajaran** — membuat file sparse 1 GB untuk memahami cara kerja NTFS sparse file.

### Penggunaan
```bash
create_sparse_dummy.exe
```

### Apa yang Dilakukan
1. Membuat file `sparse_test_1GB.bin` (1 GB logical size)
2. Menandai sebagai sparse (`FSCTL_SET_SPARSE`)
3. Men-zero seluruh isi (`FSCTL_SET_ZERO_DATA`)
4. Hasil: file 1 GB yang hanya menggunakan 0 bytes di disk

---

## Cara Kerja Teknis

### Arsitektur Keseluruhan

```
┌─────────────────────────────────────────────────────────────┐
│                    rar_extract_holepunch                     │
│                                                             │
│  ┌─────────────┐   ┌──────────────┐   ┌─────────────────┐  │
│  │ RAR Parser   │   │  UnRAR.exe   │   │  Windows API    │  │
│  │ (built-in)   │   │  (external)  │   │                 │  │
│  │              │   │              │   │ FSCTL_SET_SPARSE │  │
│  │ Parse header │──▶│ Extract file │──▶│ FSCTL_SET_ZERO   │  │
│  │ Get offsets  │   │ Validate CRC │   │ _DATA           │  │
│  └─────────────┘   └──────────────┘   └─────────────────┘  │
│                                                             │
│  Input: Game.rar     Output: C:\Games\*     RAR: sparse     │
└─────────────────────────────────────────────────────────────┘
```

### Proses per File

```
                    File RAR
                    ┌──────────────────────────────────────┐
                    │ HEADER A │ ████ DATA A ████ │ HEADER B │
                    └──────────┴──────────────────┴─────────┘
                               │                  │
Step 1: Parse          dataOffset             dataEnd
        ──────────▶    = headerOffset          = dataOffset
                       + headerSize            + packSize

Step 2: Align          safeZeroStart          safeZeroEnd
        ──────────▶    = AlignUp(dataOffset)  = AlignDown(dataEnd)
                       (geser MAJU ▶)          (◀ geser MUNDUR)

Step 3: Extract        UnRAR.exe x "archive.rar" "fileA" "dest\"

Step 4: Validate       Exit code == 0? (UnRAR CRC check internal)

Step 5: Punch          FSCTL_SET_ZERO_DATA(safeZeroStart, safeZeroEnd)
                    ┌──────────────────────────────────────┐
                    │ HEADER A │ ░░░ SPARSE ░░░░ │ HEADER B │
                    └──────────┴──────────────────┴─────────┘
                               ↑ cluster didealokasi ↑
```

---

## Cluster Alignment 4KB

Ini adalah **kunci keamanan** agar file RAR tidak rusak.

### Mengapa Perlu Alignment?

NTFS hanya bisa mendealokasi cluster secara utuh (1 cluster = 4096 bytes).
Jika kita men-zero range yang tidak selaras dengan batas cluster:
- Byte di **awal** range bisa menimpa akhir header → **header rusak**
- Byte di **akhir** range bisa menimpa awal header berikutnya → **header rusak**

### Formula Alignment

```cpp
static inline int64_t AlignDown(int64_t v, int64_t a) {
    return v & ~(a - 1);     // Bulatkan KE BAWAH ke kelipatan a
}

static inline int64_t AlignUp(int64_t v, int64_t a) {
    return (v + a - 1) & ~(a - 1);  // Bulatkan KE ATAS ke kelipatan a
}
```

### Contoh Visualisasi

```
Offset:        0    4096    8192   12288   16384   20480   24576
Cluster:       |----C0----|----C1----|----C2----|----C3----|----C4----|----C5----|
               |                                                                 |
Header A:      [HHHHH]                                                           |
Data A:              [DDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDD]  |
Header B:                                                                  [HHHH]|
               |                                                                 |
dataOffset:          ^--- 150                                                    |
dataEnd:                                                              23500 ---^ |
               |                                                                 |
safeZeroStart:      4096 --- AlignUp(150, 4096)                                  |
safeZeroEnd:                                                     20480 --- AlignDown(23500, 4096)
               |                                                                 |
ZERO RANGE:         |░░░░░░░░░░░░░░░░ SAFE TO ZERO ░░░░░░░░░░░░|                |
               [HHHHH][kept][░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░][kept][HHHH]    |
               ^header^     ^--- cluster-aligned zero region ---^      ^header   |
                 aman           NTFS bisa dealokasi cluster              aman     |
```

**Prinsip:**
- `AlignUp(dataOffset)` → geser **maju** → **lindungi header sebelumnya**
- `AlignDown(dataEnd)` → geser **mundur** → **lindungi header sesudahnya**
- Jika `safeZeroEnd ≤ safeZeroStart` → data terlalu kecil, **skip** (jangan punch)

---

## Format RAR yang Didukung

### RAR 4.x

| Properti | Nilai |
|----------|-------|
| Signature | `52 61 72 21 1A 07 00` (7 bytes) |
| Header type file | `0x74` (HEAD3_FILE) |
| Header structure | Fixed-size fields (CRC 2B, Type 1B, Flags 2B, Size 2B, ...) |
| Path separator | Backslash `\` |
| Unicode | Flag `LHD_UNICODE` (0x0200) |

### RAR 5.0

| Properti | Nilai |
|----------|-------|
| Signature | `52 61 72 21 1A 07 01 00` (8 bytes) |
| Header type file | `0x02` (HEAD5_FILE) |
| Header structure | Variable-length integer (vint) untuk size dan flags |
| Path separator | Forward slash `/` |
| Unicode | UTF-8 natively |

### VInt (Variable-Length Integer)

RAR 5.0 menggunakan encoding vint untuk menyimpan bilangan bulat variable-length:

```
Setiap byte: [C][6..0]
  C = continuation bit (1 = ada byte berikutnya)
  6..0 = 7 bit data

Contoh:
  0x05       → 5
  0x80 0x01  → 128  (0x00 | (0x01 << 7))
  0xFF 0x01  → 255  (0x7F | (0x01 << 7))
```

---

## Penanganan Edge Case

| Edge Case | Handling |
|-----------|----------|
| **File 0-byte** (packSize=0) | Diekstrak sebagai file kosong, SKIP hole-punch |
| **Directory entry** | SKIP (tidak diekstrak, tidak di-punch) |
| **File < 1 cluster** (< 4KB packed) | Diekstrak, SKIP hole-punch (terlalu kecil) |
| **Arsip solid** | Mode batch: extract ALL → punch ALL |
| **Arsip multi-volume** | Terdeteksi, warning ditampilkan |
| **File terenkripsi** | Terdeteksi via flag, handling tergantung password |
| **Extract gagal** | Data dilindungi — SKIP hole-punch untuk file itu |
| **Split file** (across volumes) | Flag `splitBefore`/`splitAfter` terdeteksi |

---

## Referensi API Windows

### FSCTL_SET_SPARSE

Menandai file sebagai sparse. Setelah ditandai, NTFS mengizinkan dealokasi cluster via `FSCTL_SET_ZERO_DATA`.

```cpp
FILE_SET_SPARSE_BUFFER sb = { TRUE };
DeviceIoControl(hFile, FSCTL_SET_SPARSE, &sb, sizeof(sb), NULL, 0, &ret, NULL);
```

### FSCTL_SET_ZERO_DATA

Men-zero range byte dan mendealokasi cluster yang sepenuhnya tercover.

```cpp
FILE_ZERO_DATA_INFORMATION zdi;
zdi.FileOffset.QuadPart    = safeZeroStart;   // HARUS cluster-aligned
zdi.BeyondFinalZero.QuadPart = safeZeroEnd;   // HARUS cluster-aligned
DeviceIoControl(hFile, FSCTL_SET_ZERO_DATA, &zdi, sizeof(zdi), NULL, 0, &ret, NULL);
```

### GetCompressedFileSize

Mendapatkan ukuran fisik file di disk (sparse-aware). Berbeda dengan `GetFileSize` yang mengembalikan ukuran logical.

```cpp
DWORD hi;
DWORD lo = GetCompressedFileSizeA(path, &hi);
int64_t diskUsage = ((int64_t)hi << 32) | lo;
```

---

## Known Issues

### 1. Test Layer 2 Bug (rar_holepunch_test.cpp)
Layer 2 Part A menggunakan C stdio (`fopen`/`fread`) untuk membaca sparse region.
Ini dapat memberikan hasil false-negative pada file sparse besar.
**Fix:** Migrasi ke Windows API (`CreateFile`/`ReadFile`).

### 2. Path Separator pada UnRAR
Nama file di dalam arsip RAR bisa menggunakan forward slash `/` (RAR5) atau backslash `\` (RAR4).
Program sudah menormalisasi ke backslash sebelum memanggil UnRAR.exe, tapi edge case
dengan karakter spesial pada nama file belum sepenuhnya diuji.

---

## Lisensi

Project ini dibuat untuk keperluan pribadi/edukasi.
Source code UnRAR di folder `unrar/` memiliki lisensi tersendiri dari Alexander Roshal.
