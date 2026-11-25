#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wincodec.h>
#include <wrl/client.h>

#pragma comment(lib, "windowscodecs.lib")

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "protocol.h"

namespace omni::common {

constexpr size_t CLIPBOARD_TEXT_MAX_BYTES = 4 * 1024 * 1024;
constexpr uint8_t CLIPBOARD_FORMAT_COMPRESSED_BIT = 0x80;

// Fast lossless LZ77-style byte compressor tailored for clipboard UTF-8 text / file blobs.
// Wire format: uint32_t LE raw_size + token stream:
//   tag < 0x80 : (tag + 1) raw literal bytes follow
//   tag >= 0x80: backref length = (tag & 0x7F) + 3, followed by uint16_t LE distance (1..65535)
inline bool CompressClipboardPayload(const std::string& raw, std::string& out_compressed) {
    out_compressed.clear();
    if (raw.size() < 128 || raw.size() > CLIPBOARD_MAX_BYTES) return false;

    const uint8_t* src = reinterpret_cast<const uint8_t*>(raw.data());
    const size_t n = raw.size();
    std::string out;
    out.reserve(4 + n / 2);
    uint32_t raw_sz = static_cast<uint32_t>(n);
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<char>((raw_sz >> (i * 8)) & 0xFFu));

    std::vector<int32_t> head(4096, -1);
    auto hash3 = [&](size_t p) -> uint32_t {
        uint32_t v = static_cast<uint32_t>(src[p]) |
                     (static_cast<uint32_t>(src[p + 1]) << 8) |
                     (static_cast<uint32_t>(src[p + 2]) << 16);
        return ((v * 2654435761u) >> 20) & 0xFFFu;
    };

    size_t pos = 0;
    size_t lit_start = 0;
    auto flush_literals = [&](size_t end_pos) {
        size_t i = lit_start;
        while (i < end_pos) {
            size_t chunk = std::min<size_t>(128, end_pos - i);
            out.push_back(static_cast<char>(chunk - 1));
            out.append(reinterpret_cast<const char*>(src + i), chunk);
            i += chunk;
        }
        lit_start = end_pos;
    };

    while (pos + 3 <= n) {
        uint32_t h = hash3(pos);
        int32_t prev = head[h];
        head[h] = static_cast<int32_t>(pos);

        size_t best_len = 0;
        size_t best_dist = 0;
        if (prev >= 0) {
            size_t p = static_cast<size_t>(prev);
            size_t dist = pos - p;
            if (dist >= 1 && dist <= 65535 &&
                src[p] == src[pos] && src[p + 1] == src[pos + 1] && src[p + 2] == src[pos + 2]) {
                size_t max_l = std::min<size_t>(130, n - pos);
                size_t l = 3;
                while (l < max_l && src[p + l] == src[pos + l]) {
                    ++l;
                }
                if (l >= 4 || dist < 4096) {
                    best_len = l;
                    best_dist = dist;
                }
            }
        }

        if (best_len >= 3) {
            if (pos > lit_start) flush_literals(pos);
            out.push_back(static_cast<char>(0x80u | ((best_len - 3) & 0x7Fu)));
            out.push_back(static_cast<char>(best_dist & 0xFFu));
            out.push_back(static_cast<char>((best_dist >> 8) & 0xFFu));
            for (size_t k = 1; k < best_len && (pos + k + 3) <= n; ++k) {
                head[hash3(pos + k)] = static_cast<int32_t>(pos + k);
            }
            pos += best_len;
            lit_start = pos;
            if (out.size() >= n) return false;
        } else {
            ++pos;
            if (out.size() + (pos - lit_start) >= n) return false;
        }
    }
    if (lit_start < n) flush_literals(n);
    if (out.size() >= n) return false;
    out_compressed = std::move(out);
    return true;
}

inline bool DecompressClipboardPayload(const std::string& comp, std::string& out_raw) {
    out_raw.clear();
    if (comp.size() < 4) return false;
    const uint8_t* src = reinterpret_cast<const uint8_t*>(comp.data());
    uint32_t raw_sz = static_cast<uint32_t>(src[0]) |
                      (static_cast<uint32_t>(src[1]) << 8) |
                      (static_cast<uint32_t>(src[2]) << 16) |
                      (static_cast<uint32_t>(src[3]) << 24);
    if (raw_sz == 0 || raw_sz > CLIPBOARD_MAX_BYTES) return false;

    out_raw.reserve(raw_sz);
    size_t i = 4;
    while (i < comp.size()) {
        uint8_t tag = src[i++];
        if ((tag & 0x80u) == 0) {
            size_t lit_len = static_cast<size_t>(tag) + 1;
            if (i + lit_len > comp.size() || out_raw.size() + lit_len > raw_sz) return false;
            out_raw.append(reinterpret_cast<const char*>(src + i), lit_len);
            i += lit_len;
        } else {
            if (i + 2 > comp.size()) return false;
            size_t match_len = static_cast<size_t>(tag & 0x7Fu) + 3;
            size_t dist = static_cast<size_t>(src[i]) | (static_cast<size_t>(src[i + 1]) << 8);
            i += 2;
            if (dist == 0 || dist > out_raw.size() || out_raw.size() + match_len > raw_sz) return false;
            for (size_t k = 0; k < match_len; ++k) {
                char ch = out_raw[out_raw.size() - dist];
                out_raw.push_back(ch);
            }
        }
    }
    return out_raw.size() == raw_sz;
}

struct ClipboardFileEntry {
    std::string rel_path_utf8;
    std::string content;
};

inline std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

inline std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

inline bool IsSafeRelativeClipboardPath(const std::string& rel) {
    if (rel.empty() || rel.size() > 512) return false;
    if (rel.front() == '/' || rel.front() == '\\') return false;
    if (rel.find(':') != std::string::npos || rel.find('\0') != std::string::npos) return false;
    size_t pos = 0;
    while (pos <= rel.size()) {
        size_t next = rel.find_first_of("/\\", pos);
        std::string comp = (next == std::string::npos) ? rel.substr(pos) : rel.substr(pos, next - pos);
        if (comp.empty() || comp == "." || comp == "..") return false;
        if (next == std::string::npos) break;
        pos = next + 1;
    }
    return true;
}

inline void AppendUint16Le(std::string& buf, uint16_t v) {
    buf.push_back(static_cast<char>(v & 0xFFu));
    buf.push_back(static_cast<char>((v >> 8) & 0xFFu));
}

inline void AppendUint32Le(std::string& buf, uint32_t v) {
    for (int i = 0; i < 4; ++i) buf.push_back(static_cast<char>((v >> (i * 8)) & 0xFFu));
}

inline void AppendUint64Le(std::string& buf, uint64_t v) {
    for (int i = 0; i < 8; ++i) buf.push_back(static_cast<char>((v >> (i * 8)) & 0xFFu));
}

inline bool ReadUint16Le(const std::string& buf, size_t& off, uint16_t& out) {
    if (off + 2 > buf.size()) return false;
    out = static_cast<uint16_t>(static_cast<unsigned char>(buf[off])) |
          (static_cast<uint16_t>(static_cast<unsigned char>(buf[off + 1])) << 8);
    off += 2;
    return true;
}

inline bool ReadUint32Le(const std::string& buf, size_t& off, uint32_t& out) {
    if (off + 4 > buf.size()) return false;
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
        v |= (static_cast<uint32_t>(static_cast<unsigned char>(buf[off + i])) << (i * 8));
    }
    off += 4;
    out = v;
    return true;
}

inline bool ReadUint64Le(const std::string& buf, size_t& off, uint64_t& out) {
    if (off + 8 > buf.size()) return false;
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= (static_cast<uint64_t>(static_cast<unsigned char>(buf[off + i])) << (i * 8));
    }
    off += 8;
    out = v;
    return true;
}

inline bool SerializeClipboardFiles(
    const std::vector<std::string>& roots,
    const std::vector<ClipboardFileEntry>& files,
    std::string& out_blob) {
    out_blob.clear();
    if (roots.empty() || roots.size() > 128 || files.size() > 2048) return false;

    std::string blob;
    blob.reserve(4096);
    blob.append("SNFL", 4);
    AppendUint32Le(blob, static_cast<uint32_t>(roots.size()));
    for (const auto& r : roots) {
        if (!IsSafeRelativeClipboardPath(r) || r.size() > 512) return false;
        AppendUint16Le(blob, static_cast<uint16_t>(r.size()));
        blob.append(r);
        if (blob.size() > CLIPBOARD_MAX_BYTES) return false;
    }

    AppendUint32Le(blob, static_cast<uint32_t>(files.size()));
    for (const auto& f : files) {
        if (!IsSafeRelativeClipboardPath(f.rel_path_utf8) || f.rel_path_utf8.size() > 512) return false;
        if (blob.size() + 10 + f.rel_path_utf8.size() + f.content.size() > CLIPBOARD_MAX_BYTES) {
            return false;
        }
        AppendUint16Le(blob, static_cast<uint16_t>(f.rel_path_utf8.size()));
        AppendUint64Le(blob, static_cast<uint64_t>(f.content.size()));
        blob.append(f.rel_path_utf8);
        blob.append(f.content);
    }

    out_blob = std::move(blob);
    return out_blob.size() <= CLIPBOARD_MAX_BYTES;
}

inline bool DeserializeClipboardFiles(
    const std::string& blob,
    std::vector<std::string>& out_roots,
    std::vector<ClipboardFileEntry>& out_files) {
    out_roots.clear();
    out_files.clear();
    if (blob.size() < 12 || blob.size() > CLIPBOARD_MAX_BYTES) return false;
    if (std::memcmp(blob.data(), "SNFL", 4) != 0) return false;

    size_t off = 4;
    uint32_t root_count = 0;
    if (!ReadUint32Le(blob, off, root_count) || root_count == 0 || root_count > 128) return false;
    out_roots.reserve(root_count);
    for (uint32_t i = 0; i < root_count; ++i) {
        uint16_t len = 0;
        if (!ReadUint16Le(blob, off, len) || off + len > blob.size()) return false;
        std::string r = blob.substr(off, len);
        off += len;
        if (!IsSafeRelativeClipboardPath(r)) return false;
        out_roots.push_back(std::move(r));
    }

    uint32_t file_count = 0;
    if (!ReadUint32Le(blob, off, file_count) || file_count > 2048) return false;
    out_files.reserve(file_count);
    for (uint32_t i = 0; i < file_count; ++i) {
        uint16_t path_len = 0;
        uint64_t sz = 0;
        if (!ReadUint16Le(blob, off, path_len) || !ReadUint64Le(blob, off, sz)) return false;
        if (off + path_len > blob.size()) return false;
        std::string rel = blob.substr(off, path_len);
        off += path_len;
        if (!IsSafeRelativeClipboardPath(rel)) return false;
        if (sz > CLIPBOARD_MAX_BYTES || off + sz > blob.size()) return false;
        ClipboardFileEntry entry;
        entry.rel_path_utf8 = std::move(rel);
        entry.content.assign(blob.data() + off, static_cast<size_t>(sz));
        off += static_cast<size_t>(sz);
        out_files.push_back(std::move(entry));
    }
    return off == blob.size();
}

inline uint64_t ComputeClipboardFnv1a64(const std::string& text) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : text) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

inline bool Win32GetClipboardTextUtf8(std::string& out_utf8) {
    out_utf8.clear();
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        return false;
    }

    bool opened = false;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (OpenClipboard(nullptr)) {
            opened = true;
            break;
        }
        Sleep(2);
    }
    if (!opened) return false;

    bool ok = false;
    HANDLE hdata = GetClipboardData(CF_UNICODETEXT);
    if (hdata) {
        const wchar_t* wstr = static_cast<const wchar_t*>(GlobalLock(hdata));
        if (wstr) {
            int utf8_len = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
            if (utf8_len > 1) {
                std::string raw(static_cast<size_t>(utf8_len - 1), '\0');
                WideCharToMultiByte(CP_UTF8, 0, wstr, -1, raw.data(), utf8_len - 1, nullptr, nullptr);
                if (raw.size() > CLIPBOARD_TEXT_MAX_BYTES) {
                    // Trim cleanly on UTF-8 leading-byte boundary
                    size_t cut = CLIPBOARD_TEXT_MAX_BYTES;
                    while (cut > 0 && (static_cast<unsigned char>(raw[cut]) & 0xC0u) == 0x80u) {
                        --cut;
                    }
                    raw.resize(cut);
                }
                out_utf8 = std::move(raw);
                ok = !out_utf8.empty();
            }
            GlobalUnlock(hdata);
        }
    }
    CloseClipboard();
    return ok;
}

inline bool Win32SetClipboardTextUtf8(const std::string& utf8) {
    if (utf8.empty() || utf8.size() > CLIPBOARD_TEXT_MAX_BYTES) {
        return false;
    }

    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (wlen <= 0) return false;

    HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, static_cast<size_t>(wlen + 1) * sizeof(wchar_t));
    if (!hmem) return false;

    wchar_t* dst = static_cast<wchar_t*>(GlobalLock(hmem));
    if (!dst) {
        GlobalFree(hmem);
        return false;
    }
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), dst, wlen);
    dst[wlen] = L'\0';
    GlobalUnlock(hmem);

    bool opened = false;
    for (int attempt = 0; attempt < 8; ++attempt) {
        if (OpenClipboard(nullptr)) {
            opened = true;
            break;
        }
        Sleep(5);
    }
    if (!opened) {
        GlobalFree(hmem);
        return false;
    }

    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, hmem)) {
        CloseClipboard();
        GlobalFree(hmem);
        return false;
    }
    // Clipboard owns hmem after SetClipboardData succeeds
    CloseClipboard();
    return true;
}

inline bool Win32GetClipboardFilesPayload(std::string& out_blob) {
    out_blob.clear();
    if (!IsClipboardFormatAvailable(CF_HDROP)) {
        return false;
    }

    bool opened = false;
    for (int attempt = 0; attempt < 4; ++attempt) {
        if (OpenClipboard(nullptr)) {
            opened = true;
            break;
        }
        Sleep(3);
    }
    if (!opened) return false;

    std::vector<std::filesystem::path> src_paths;
    HDROP hdrop = static_cast<HDROP>(GetClipboardData(CF_HDROP));
    if (hdrop) {
        UINT count = DragQueryFileW(hdrop, 0xFFFFFFFFu, nullptr, 0);
        for (UINT i = 0; i < count && i < 128; ++i) {
            UINT len = DragQueryFileW(hdrop, i, nullptr, 0);
            if (len > 0 && len < 32768) {
                std::wstring buf(len + 1, L'\0');
                if (DragQueryFileW(hdrop, i, buf.data(), len + 1) > 0) {
                    buf.resize(len);
                    src_paths.emplace_back(std::move(buf));
                }
            }
        }
    }
    CloseClipboard();

    if (src_paths.empty()) return false;

    std::vector<std::string> roots;
    std::vector<ClipboardFileEntry> entries;
    size_t est_bytes = 64;

    auto read_file_into_entry = [&](const std::filesystem::path& full_path, const std::string& rel_utf8) -> bool {
        std::error_code ec;
        auto sz = std::filesystem::file_size(full_path, ec);
        if (ec || sz > CLIPBOARD_MAX_BYTES || est_bytes + 520 + static_cast<size_t>(sz) > CLIPBOARD_MAX_BYTES) {
            return false;
        }
        std::ifstream ifs(full_path, std::ios::binary);
        if (!ifs) return false;
        ClipboardFileEntry entry;
        entry.rel_path_utf8 = rel_utf8;
        entry.content.resize(static_cast<size_t>(sz));
        if (sz > 0) {
            ifs.read(entry.content.data(), static_cast<std::streamsize>(sz));
            if (!ifs) return false;
        }
        est_bytes += 10 + entry.rel_path_utf8.size() + entry.content.size();
        entries.push_back(std::move(entry));
        return true;
    };

    for (const auto& p : src_paths) {
        std::error_code ec;
        std::wstring fname_w = p.filename().wstring();
        std::string root_utf8 = WideToUtf8(fname_w);
        if (!IsSafeRelativeClipboardPath(root_utf8)) continue;

        if (std::filesystem::is_regular_file(p, ec)) {
            if (!read_file_into_entry(p, root_utf8)) return false;
            roots.push_back(std::move(root_utf8));
        } else if (std::filesystem::is_directory(p, ec)) {
            roots.push_back(root_utf8);
            std::filesystem::path base_parent = p.parent_path();
            for (std::filesystem::recursive_directory_iterator it(
                     p, std::filesystem::directory_options::skip_permission_denied, ec);
                 !ec && it != std::filesystem::recursive_directory_iterator();
                 it.increment(ec)) {
                if (it->is_symlink(ec)) continue;
                if (it->is_regular_file(ec)) {
                    std::filesystem::path rel_p = std::filesystem::relative(it->path(), base_parent, ec);
                    if (ec) continue;
                    std::string rel_utf8 = WideToUtf8(rel_p.generic_wstring());
                    if (!IsSafeRelativeClipboardPath(rel_utf8)) continue;
                    if (!read_file_into_entry(it->path(), rel_utf8)) return false;
                }
            }
        }
    }

    if (roots.empty()) return false;
    return SerializeClipboardFiles(roots, entries, out_blob);
}

inline std::filesystem::path GetClipboardDropStagingRoot() {
    std::error_code ec;
    std::filesystem::path prog_data("C:\\ProgramData\\Omni_RD\\clipboard_drop");
    std::filesystem::create_directories(prog_data, ec);
    if (!ec && std::filesystem::exists(prog_data, ec)) {
        return prog_data;
    }
    wchar_t tmp_buf[MAX_PATH] = {};
    DWORD len = GetTempPathW(MAX_PATH, tmp_buf);
    std::filesystem::path fallback = (len > 0)
        ? (std::filesystem::path(tmp_buf) / L"Omni_RD_Drop")
        : std::filesystem::path(L"C:\\Temp\\Omni_RD_Drop");
    std::filesystem::create_directories(fallback, ec);
    return fallback;
}

inline bool Win32SetClipboardFilesPayload(const std::string& blob) {
    std::vector<std::string> roots;
    std::vector<ClipboardFileEntry> files;
    if (!DeserializeClipboardFiles(blob, roots, files) || roots.empty()) {
        return false;
    }

    static std::atomic<uint64_t> s_drop_seq{1};
    std::filesystem::path stage_root = GetClipboardDropStagingRoot();
    std::error_code ec;

    // Prune older transfer directories beyond the 4 newest to keep disk footprint bounded
    std::vector<std::filesystem::directory_entry> old_dirs;
    for (const auto& de : std::filesystem::directory_iterator(stage_root, ec)) {
        if (de.is_directory(ec)) {
            old_dirs.push_back(de);
        }
    }
    if (old_dirs.size() > 4) {
        std::sort(old_dirs.begin(), old_dirs.end(), [](const auto& a, const auto& b) {
            std::error_code e1, e2;
            return a.last_write_time(e1) < b.last_write_time(e2);
        });
        for (size_t i = 0; i + 4 < old_dirs.size(); ++i) {
            std::filesystem::remove_all(old_dirs[i].path(), ec);
        }
    }

    std::wstring xfer_name = L"xfer_" + std::to_wstring(GetTickCount64()) + L"_" +
                             std::to_wstring(s_drop_seq.fetch_add(1, std::memory_order_relaxed));
    std::filesystem::path xfer_dir = stage_root / xfer_name;
    if (!std::filesystem::create_directories(xfer_dir, ec) && ec) {
        return false;
    }

    for (const auto& r : roots) {
        std::filesystem::path rp = xfer_dir / Utf8ToWide(r);
        bool is_root_file = false;
        for (const auto& f : files) {
            if (f.rel_path_utf8 == r) {
                is_root_file = true;
                break;
            }
        }
        if (!is_root_file) {
            std::filesystem::create_directories(rp, ec);
        }
    }

    for (const auto& f : files) {
        std::filesystem::path dst_path = xfer_dir / Utf8ToWide(f.rel_path_utf8);
        std::filesystem::create_directories(dst_path.parent_path(), ec);
        std::ofstream ofs(dst_path, std::ios::binary | std::ios::trunc);
        if (!ofs) return false;
        if (!f.content.empty()) {
            ofs.write(f.content.data(), static_cast<std::streamsize>(f.content.size()));
            if (!ofs) return false;
        }
    }

    std::wstring multi_sz;
    for (const auto& r : roots) {
        std::filesystem::path drop_item = xfer_dir / Utf8ToWide(r);
        if (!std::filesystem::exists(drop_item, ec)) continue;
        multi_sz += drop_item.wstring();
        multi_sz.push_back(L'\0');
    }
    if (multi_sz.empty()) return false;
    multi_sz.push_back(L'\0');

    size_t drop_bytes = sizeof(DROPFILES) + multi_sz.size() * sizeof(wchar_t);
    HGLOBAL hdrop = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, drop_bytes);
    if (!hdrop) return false;

    void* ptr = GlobalLock(hdrop);
    if (!ptr) {
        GlobalFree(hdrop);
        return false;
    }
    auto* df = reinterpret_cast<DROPFILES*>(ptr);
    df->pFiles = sizeof(DROPFILES);
    df->pt = { 0, 0 };
    df->fNC = FALSE;
    df->fWide = TRUE;
    std::memcpy(static_cast<uint8_t*>(ptr) + sizeof(DROPFILES),
                multi_sz.data(),
                multi_sz.size() * sizeof(wchar_t));
    GlobalUnlock(hdrop);

    HGLOBAL heffect = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
    if (heffect) {
        DWORD* p_eff = static_cast<DWORD*>(GlobalLock(heffect));
        if (p_eff) {
            *p_eff = DROPEFFECT_COPY;
            GlobalUnlock(heffect);
        }
    }

    bool opened = false;
    for (int attempt = 0; attempt < 8; ++attempt) {
        if (OpenClipboard(nullptr)) {
            opened = true;
            break;
        }
        Sleep(5);
    }
    if (!opened) {
        GlobalFree(hdrop);
        if (heffect) GlobalFree(heffect);
        return false;
    }

    EmptyClipboard();
    if (!SetClipboardData(CF_HDROP, hdrop)) {
        CloseClipboard();
        GlobalFree(hdrop);
        if (heffect) GlobalFree(heffect);
        return false;
    }
    if (heffect) {
        UINT cf_drop_effect = RegisterClipboardFormatA("Preferred DropEffect");
        if (!cf_drop_effect || !SetClipboardData(cf_drop_effect, heffect)) {
            GlobalFree(heffect);
        }
    }
    CloseClipboard();
    return true;
}

inline std::vector<std::vector<uint8_t>> BuildClipboardFragments(
    const std::string& payload,
    uint8_t msg_type,
    uint32_t transfer_id,
    uint8_t format = CLIPBOARD_FORMAT_TEXT) {
    std::vector<std::vector<uint8_t>> packets;
    uint8_t base_format = format & 0x7Fu;
    size_t max_allowed = (base_format == CLIPBOARD_FORMAT_TEXT) ? CLIPBOARD_TEXT_MAX_BYTES : CLIPBOARD_MAX_BYTES;
    if (payload.empty() || payload.size() > max_allowed) {
        return packets;
    }

    uint8_t wire_format = base_format;
    std::string compressed;
    const std::string* wire_ptr = &payload;
    if (base_format != CLIPBOARD_FORMAT_IMAGE && CompressClipboardPayload(payload, compressed)) {
        wire_ptr = &compressed;
        wire_format |= CLIPBOARD_FORMAT_COMPRESSED_BIT;
    }

    uint16_t total_frags = static_cast<uint16_t>((wire_ptr->size() + CLIPBOARD_CHUNK_BYTES - 1) / CLIPBOARD_CHUNK_BYTES);
    uint64_t hash = ComputeClipboardFnv1a64(*wire_ptr);
    uint32_t total_bytes = static_cast<uint32_t>(wire_ptr->size());
    packets.reserve(total_frags);

    for (uint16_t i = 0; i < total_frags; ++i) {
        size_t offset = static_cast<size_t>(i) * CLIPBOARD_CHUNK_BYTES;
        uint16_t chunk_len = static_cast<uint16_t>(std::min<size_t>(CLIPBOARD_CHUNK_BYTES, wire_ptr->size() - offset));

        std::vector<uint8_t> pkt_bytes(CLIPBOARD_FRAGMENT_HEADER_SIZE + chunk_len, 0);
        auto* pkt = reinterpret_cast<ClipboardFragmentPacket*>(pkt_bytes.data());
        pkt->msg_type = msg_type;
        pkt->format = wire_format;
        pkt->fragment_idx = i;
        pkt->total_fragments = total_frags;
        pkt->chunk_len = chunk_len;
        pkt->transfer_id = transfer_id;
        pkt->total_bytes = total_bytes;
        pkt->content_hash = hash;
        std::memcpy(pkt_bytes.data() + CLIPBOARD_FRAGMENT_HEADER_SIZE, wire_ptr->data() + offset, chunk_len);
        packets.push_back(std::move(pkt_bytes));
    }
    return packets;
}

class ClipboardReassembler {
public:
    bool AcceptFragment(const uint8_t* raw, size_t raw_len, std::string& out_complete_payload, uint8_t* out_format = nullptr) {
        out_complete_payload.clear();
        if (!raw || raw_len < CLIPBOARD_FRAGMENT_HEADER_SIZE) return false;

        ClipboardFragmentPacket hdr = {};
        std::memcpy(&hdr, raw, CLIPBOARD_FRAGMENT_HEADER_SIZE);

        uint8_t base_fmt = hdr.format & 0x7Fu;
        if ((base_fmt != CLIPBOARD_FORMAT_TEXT &&
             base_fmt != CLIPBOARD_FORMAT_FILES &&
             base_fmt != CLIPBOARD_FORMAT_IMAGE) ||
            hdr.total_fragments == 0 ||
            hdr.fragment_idx >= hdr.total_fragments ||
            hdr.total_bytes == 0 || hdr.total_bytes > CLIPBOARD_MAX_BYTES ||
            hdr.chunk_len == 0 || hdr.chunk_len > CLIPBOARD_CHUNK_BYTES) {
            return false;
        }
        if (raw_len < CLIPBOARD_FRAGMENT_HEADER_SIZE + hdr.chunk_len) {
            return false;
        }
        size_t expected_offset = static_cast<size_t>(hdr.fragment_idx) * CLIPBOARD_CHUNK_BYTES;
        if (expected_offset + hdr.chunk_len > hdr.total_bytes) {
            return false;
        }

        if (!active_ || active_transfer_id_ != hdr.transfer_id ||
            active_format_ != hdr.format ||
            total_bytes_ != hdr.total_bytes || total_fragments_ != hdr.total_fragments ||
            expected_hash_ != hdr.content_hash) {
            active_ = true;
            active_transfer_id_ = hdr.transfer_id;
            active_format_ = hdr.format;
            total_bytes_ = hdr.total_bytes;
            total_fragments_ = hdr.total_fragments;
            expected_hash_ = hdr.content_hash;
            buffer_.assign(hdr.total_bytes, '\0');
            received_frags_.assign(hdr.total_fragments, 0);
            received_count_ = 0;
        }

        if (!received_frags_[hdr.fragment_idx]) {
            const char* payload = reinterpret_cast<const char*>(raw + CLIPBOARD_FRAGMENT_HEADER_SIZE);
            std::memcpy(buffer_.data() + expected_offset, payload, hdr.chunk_len);
            received_frags_[hdr.fragment_idx] = 1;
            received_count_++;
        }

        if (received_count_ < total_fragments_) {
            return false;
        }

        active_ = false;
        if (ComputeClipboardFnv1a64(buffer_) != expected_hash_) {
            return false;
        }
        bool is_compressed = (active_format_ & CLIPBOARD_FORMAT_COMPRESSED_BIT) != 0;
        uint8_t clean_fmt = active_format_ & 0x7Fu;
        if (is_compressed) {
            std::string decompressed;
            if (!DecompressClipboardPayload(buffer_, decompressed)) {
                return false;
            }
            if (clean_fmt == CLIPBOARD_FORMAT_TEXT && decompressed.size() > CLIPBOARD_TEXT_MAX_BYTES) {
                return false;
            }
            out_complete_payload.swap(decompressed);
        } else {
            out_complete_payload.swap(buffer_);
        }
        if (out_format) *out_format = clean_fmt;
        return true;
    }

    void Reset() {
        active_ = false;
        buffer_.clear();
        received_frags_.clear();
        received_count_ = 0;
    }

private:
    bool active_ = false;
    uint32_t active_transfer_id_ = 0;
    uint8_t active_format_ = 0;
    uint32_t total_bytes_ = 0;
    uint16_t total_fragments_ = 0;
    uint16_t received_count_ = 0;
    uint64_t expected_hash_ = 0;
    std::string buffer_;
    std::vector<uint8_t> received_frags_;
};

inline bool Win32GetClipboardImagePng(std::string& out_png) {
    out_png.clear();
    if (!IsClipboardFormatAvailable(CF_DIB)) {
        return false;
    }
    bool opened = false;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (OpenClipboard(nullptr)) {
            opened = true;
            break;
        }
        Sleep(2);
    }
    if (!opened) return false;

    std::vector<uint8_t> dib_bytes;
    HANDLE hData = GetClipboardData(CF_DIB);
    if (hData) {
        SIZE_T sz = GlobalSize(hData);
        const void* ptr = GlobalLock(hData);
        if (ptr && sz >= sizeof(BITMAPINFOHEADER) && sz <= 64u * 1024u * 1024u) {
            dib_bytes.resize(sz);
            std::memcpy(dib_bytes.data(), ptr, sz);
        }
        if (ptr) GlobalUnlock(hData);
    }
    CloseClipboard();
    if (dib_bytes.size() < sizeof(BITMAPINFOHEADER)) return false;

    const auto* bih = reinterpret_cast<const BITMAPINFOHEADER*>(dib_bytes.data());
    DWORD colors = bih->biClrUsed;
    if (colors == 0 && bih->biBitCount <= 8) colors = 1u << bih->biBitCount;
    DWORD mask_bytes = (bih->biCompression == BI_BITFIELDS && bih->biSize == sizeof(BITMAPINFOHEADER)) ? 12u : 0u;
    DWORD pixel_offset = bih->biSize + colors * 4u + mask_bytes;
    if (pixel_offset >= dib_bytes.size()) return false;

    std::vector<uint8_t> bmp_bytes(sizeof(BITMAPFILEHEADER) + dib_bytes.size());
    auto* bfh = reinterpret_cast<BITMAPFILEHEADER*>(bmp_bytes.data());
    bfh->bfType = 0x4D42;
    bfh->bfSize = static_cast<DWORD>(bmp_bytes.size());
    bfh->bfReserved1 = 0;
    bfh->bfReserved2 = 0;
    bfh->bfOffBits = sizeof(BITMAPFILEHEADER) + pixel_offset;
    std::memcpy(bmp_bytes.data() + sizeof(BITMAPFILEHEADER), dib_bytes.data(), dib_bytes.size());

    HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool ok = false;
    {
        Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) && wic) {
            Microsoft::WRL::ComPtr<IWICStream> in_st;
            Microsoft::WRL::ComPtr<IWICBitmapDecoder> dec;
            Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
            if (SUCCEEDED(wic->CreateStream(&in_st)) && in_st &&
                SUCCEEDED(in_st->InitializeFromMemory(bmp_bytes.data(), static_cast<DWORD>(bmp_bytes.size()))) &&
                SUCCEEDED(wic->CreateDecoderFromStream(in_st.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) && dec &&
                SUCCEEDED(dec->GetFrame(0, &frame)) && frame) {
                UINT w = 0, h = 0;
                if (SUCCEEDED(frame->GetSize(&w, &h)) && w > 0 && h > 0 && w <= 8192 && h <= 8192) {
                    Microsoft::WRL::ComPtr<IStream> out_st;
                    Microsoft::WRL::ComPtr<IWICBitmapEncoder> enc;
                    Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> fenc;
                    if (SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &out_st)) && out_st &&
                        SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) && enc &&
                        SUCCEEDED(enc->Initialize(out_st.Get(), WICBitmapEncoderNoCache)) &&
                        SUCCEEDED(enc->CreateNewFrame(&fenc, nullptr)) && fenc &&
                        SUCCEEDED(fenc->Initialize(nullptr)) &&
                        SUCCEEDED(fenc->WriteSource(frame.Get(), nullptr)) &&
                        SUCCEEDED(fenc->Commit()) &&
                        SUCCEEDED(enc->Commit())) {
                        STATSTG sg = {};
                        if (SUCCEEDED(out_st->Stat(&sg, STATFLAG_NONAME)) &&
                            sg.cbSize.QuadPart > 8 && sg.cbSize.QuadPart <= CLIPBOARD_MAX_BYTES) {
                            LARGE_INTEGER zero = {};
                            out_st->Seek(zero, STREAM_SEEK_SET, nullptr);
                            out_png.resize(static_cast<size_t>(sg.cbSize.QuadPart));
                            ULONG rd = 0;
                            if (SUCCEEDED(out_st->Read(out_png.data(), static_cast<ULONG>(out_png.size()), &rd)) &&
                                rd == out_png.size()) {
                                ok = true;
                            } else {
                                out_png.clear();
                            }
                        }
                    }
                }
            }
        }
    }
    if (SUCCEEDED(hr_co)) CoUninitialize();
    return ok;
}

inline bool Win32SetClipboardImagePng(const std::string& png) {
    if (png.size() < 8 || png.size() > CLIPBOARD_MAX_BYTES) return false;

    HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HGLOBAL hDib = nullptr;
    {
        Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) && wic) {
            Microsoft::WRL::ComPtr<IWICStream> in_st;
            Microsoft::WRL::ComPtr<IWICBitmapDecoder> dec;
            Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
            if (SUCCEEDED(wic->CreateStream(&in_st)) && in_st &&
                SUCCEEDED(in_st->InitializeFromMemory(reinterpret_cast<BYTE*>(const_cast<char*>(png.data())),
                                                      static_cast<DWORD>(png.size()))) &&
                SUCCEEDED(wic->CreateDecoderFromStream(in_st.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec)) && dec &&
                SUCCEEDED(dec->GetFrame(0, &frame)) && frame) {
                UINT w = 0, h = 0;
                if (SUCCEEDED(frame->GetSize(&w, &h)) && w > 0 && h > 0 && w <= 8192 && h <= 8192) {
                    Microsoft::WRL::ComPtr<IWICFormatConverter> conv;
                    if (SUCCEEDED(wic->CreateFormatConverter(&conv)) && conv &&
                        SUCCEEDED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA,
                                                   WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
                        UINT stride = w * 4;
                        size_t img_bytes = static_cast<size_t>(stride) * h;
                        size_t total_dib = sizeof(BITMAPINFOHEADER) + img_bytes;
                        hDib = GlobalAlloc(GMEM_MOVEABLE, total_dib);
                        if (hDib) {
                            auto* ptr = static_cast<BYTE*>(GlobalLock(hDib));
                            if (ptr) {
                                auto* bih = reinterpret_cast<BITMAPINFOHEADER*>(ptr);
                                std::memset(bih, 0, sizeof(*bih));
                                bih->biSize = sizeof(BITMAPINFOHEADER);
                                bih->biWidth = static_cast<LONG>(w);
                                bih->biHeight = -static_cast<LONG>(h);
                                bih->biPlanes = 1;
                                bih->biBitCount = 32;
                                bih->biCompression = BI_RGB;
                                bih->biSizeImage = static_cast<DWORD>(img_bytes);
                                if (FAILED(conv->CopyPixels(nullptr, stride, static_cast<UINT>(img_bytes),
                                                            ptr + sizeof(BITMAPINFOHEADER)))) {
                                    GlobalUnlock(hDib);
                                    GlobalFree(hDib);
                                    hDib = nullptr;
                                } else {
                                    GlobalUnlock(hDib);
                                }
                            } else {
                                GlobalFree(hDib);
                                hDib = nullptr;
                            }
                        }
                    }
                }
            }
        }
    }
    if (SUCCEEDED(hr_co)) CoUninitialize();
    if (!hDib) return false;

    bool opened = false;
    for (int attempt = 0; attempt < 8; ++attempt) {
        if (OpenClipboard(nullptr)) {
            opened = true;
            break;
        }
        Sleep(5);
    }
    if (!opened) {
        GlobalFree(hDib);
        return false;
    }
    EmptyClipboard();
    if (!SetClipboardData(CF_DIB, hDib)) {
        CloseClipboard();
        GlobalFree(hDib);
        return false;
    }
    CloseClipboard();
    return true;
}

// Pure-state loop/echo suppression + Win32 sequence tracker for bidirectional clipboard sync.
class ClipboardSyncState {
public:
    void SeedSequence(DWORD current_seq) {
        has_seq_ = true;
        last_seq_ = current_seq;
    }

    void RecordRemoteApplied(uint64_t remote_hash, DWORD post_set_seq, int64_t now_ms) {
        has_seq_ = true;
        last_seq_ = post_set_seq;
        has_suppressed_remote_ = true;
        suppressed_remote_hash_ = remote_hash;
        suppressed_until_ms_ = now_ms + 2500;
    }

    // Returns true if a local clipboard change should be evaluated & sent to peer
    bool ShouldReadLocalOnSequence(DWORD current_seq) {
        if (!has_seq_) {
            has_seq_ = true;
            last_seq_ = current_seq;
            return false; // Seed initial baseline on first poll without clobbering peer
        }
        if (current_seq == last_seq_) {
            return false;
        }
        last_seq_ = current_seq;
        return true;
    }

    // Filters out echoes triggered by recently applied remote content
    bool ShouldSendReadPayload(const std::string& payload, int64_t now_ms, uint64_t& out_hash) {
        if (payload.empty() || payload.size() > CLIPBOARD_MAX_BYTES) return false;
        out_hash = ComputeClipboardFnv1a64(payload);
        if (has_suppressed_remote_ && now_ms <= suppressed_until_ms_ && out_hash == suppressed_remote_hash_) {
            return false;
        }
        has_suppressed_remote_ = false;
        if (has_sent_hash_ && out_hash == last_sent_hash_ && (now_ms - last_sent_ms_) < 250) {
            return false;
        }
        has_sent_hash_ = true;
        last_sent_hash_ = out_hash;
        last_sent_ms_ = now_ms;
        return true;
    }

    bool ShouldSendReadText(const std::string& utf8, int64_t now_ms, uint64_t& out_hash) {
        return ShouldSendReadPayload(utf8, now_ms, out_hash);
    }

    bool ApplyRemotePayload(const std::string& payload, uint8_t format, int64_t now_ms) {
        if (payload.empty() || payload.size() > CLIPBOARD_MAX_BYTES) return false;
        uint64_t h = ComputeClipboardFnv1a64(payload);
        if (has_suppressed_remote_ && h == suppressed_remote_hash_ && now_ms <= suppressed_until_ms_) {
            return true; // Duplicate/retransmit already applied
        }
        bool ok = false;
        if (format == CLIPBOARD_FORMAT_FILES) {
            ok = Win32SetClipboardFilesPayload(payload);
        } else if (format == CLIPBOARD_FORMAT_IMAGE) {
            ok = Win32SetClipboardImagePng(payload);
        } else {
            ok = Win32SetClipboardTextUtf8(payload);
        }
        if (!ok) {
            return false;
        }
        RecordRemoteApplied(h, GetClipboardSequenceNumber(), now_ms);
        return true;
    }

    // Apply incoming peer text safely and suppress echo back to peer
    bool ApplyRemoteText(const std::string& utf8, int64_t now_ms) {
        return ApplyRemotePayload(utf8, CLIPBOARD_FORMAT_TEXT, now_ms);
    }

    bool PollLocalPayload(std::string& out_payload, uint8_t& out_format, int64_t now_ms) {
        out_payload.clear();
        out_format = CLIPBOARD_FORMAT_TEXT;
        DWORD seq = GetClipboardSequenceNumber();
        if (!has_seq_) {
            has_seq_ = true;
            last_seq_ = seq;
            pending_retry_seq_ = 0;
            pending_retry_count_ = 0;
            return false; // Seed initial baseline on first poll without clobbering peer
        }
        if (seq == last_seq_) {
            return false;
        }
        // Prefer Files -> Text -> Image so rich apps (Excel, Teams, Word, Edge) that put BOTH
        // CF_UNICODETEXT and a bitmap preview on the clipboard sync as clean pasteable text!
        std::string payload;
        uint8_t fmt = CLIPBOARD_FORMAT_TEXT;
        bool read_ok = false;
        if (Win32GetClipboardFilesPayload(payload)) {
            fmt = CLIPBOARD_FORMAT_FILES;
            read_ok = true;
        } else if (Win32GetClipboardTextUtf8(payload)) {
            fmt = CLIPBOARD_FORMAT_TEXT;
            read_ok = true;
        } else if (Win32GetClipboardImagePng(payload)) {
            fmt = CLIPBOARD_FORMAT_IMAGE;
            read_ok = true;
        }
        if (!read_ok) {
            // Do NOT permanently consume `seq` on the first failed read: apps often hold OpenClipboard
            // open for 20-100ms right after Ctrl+C. Retry up to 5 polls (~600ms) before skipping.
            if (pending_retry_seq_ != seq) {
                pending_retry_seq_ = seq;
                pending_retry_count_ = 1;
                return false;
            }
            if (++pending_retry_count_ < 5) {
                return false;
            }
            last_seq_ = seq;
            pending_retry_seq_ = 0;
            pending_retry_count_ = 0;
            return false;
        }
        last_seq_ = seq;
        pending_retry_seq_ = 0;
        pending_retry_count_ = 0;
        uint64_t h = 0;
        if (!ShouldSendReadPayload(payload, now_ms, h)) {
            return false;
        }
        out_payload = std::move(payload);
        out_format = fmt;
        return true;
    }

    // Poll Win32 clipboard sequence; if local user copied new text, emit out_utf8 for transmission
    bool PollLocalCopy(std::string& out_utf8, int64_t now_ms) {
        uint8_t fmt = CLIPBOARD_FORMAT_TEXT;
        if (!PollLocalPayload(out_utf8, fmt, now_ms) || fmt != CLIPBOARD_FORMAT_TEXT) {
            out_utf8.clear();
            return false;
        }
        return true;
    }

private:
    bool has_seq_ = false;
    DWORD last_seq_ = 0;
    DWORD pending_retry_seq_ = 0;
    int pending_retry_count_ = 0;
    bool has_suppressed_remote_ = false;
    uint64_t suppressed_remote_hash_ = 0;
    int64_t suppressed_until_ms_ = 0;
    bool has_sent_hash_ = false;
    uint64_t last_sent_hash_ = 0;
    int64_t last_sent_ms_ = 0;
};

} // namespace omni::common
