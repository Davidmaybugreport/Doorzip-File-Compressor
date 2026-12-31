#define UNICODE
#define _UNICODE
#define NOMINMAX
#include <windows.h>
#include <winioctl.h>
#include <commctrl.h>
#include <shlwapi.h>
#include <shlobj.h>
#include <objbase.h>
#include <iostream>
#include <fstream>
#include <vector>
#include <string>
#include <algorithm>
#include <filesystem>
#include <cstdint>
#include <cstring>
#include <cwchar>

namespace fs = std::filesystem;

#if defined(_MSC_VER)
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#endif

static uint32_t crc_table[256];
static bool crc_table_computed = false;

void make_crc_table() {
    for (int n = 0; n < 256; n++) {
        uint32_t c = static_cast<uint32_t>(n);
        for (int k = 0; k < 8; k++) {
            c = (c & 1) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
        }
        crc_table[n] = c;
    }
    crc_table_computed = true;
}

uint32_t update_crc(uint32_t crc, const unsigned char* buf, size_t len) {
    if (!crc_table_computed) make_crc_table();
    uint32_t c = crc;
    for (size_t n = 0; n < len; n++) {
        c = crc_table[(c ^ buf[n]) & 0xffu] ^ (c >> 8);
    }
    return c;
}

uint32_t crc32(const unsigned char* buf, size_t len) {
    return update_crc(0xffffffffu, buf, len) ^ 0xffffffffu;
}

// ---- V5 (32-bit safe): 6.4 GB logical chunks + RAD 64-bit runs + R~P markers ----
static constexpr uint64_t CHUNK_SIZE = 6400ULL * 1024ULL * 1024ULL; // 6.4 GB logical chunk
static constexpr size_t IO_BUF_SIZE  = 16ULL * 1024ULL * 1024ULL;   // 16 MB buffer for 32-bit safety

static void CopyWStr(wchar_t* dst, size_t cap, const wchar_t* src) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = L'\0'; return; }
    std::wcsncpy(dst, src, cap - 1);
    dst[cap - 1] = L'\0';
}

static void EmitRP(std::ofstream& out) {
    out.write("R~P", 3);
}

static void EmitRun64(std::ofstream& out, unsigned char cur, uint64_t run) {
    if (run >= 4) {
        out.put('R'); out.put('A'); out.put(static_cast<char>(cur)); out.put('D');
        out.write(reinterpret_cast<const char*>(&run), 8);
    } else {
        for (uint64_t k = 0; k < run; k++) {
            if (cur == 'R') { out.put('R'); out.put('R'); }
            else out.put(static_cast<char>(cur));
        }
    }
}

bool CompressRAD(const fs::path& inPath, const fs::path& outPath) {
    std::ifstream in(inPath, std::ios::binary);
    if (!in) return false;
    std::ofstream out(outPath, std::ios::binary);
    if (!out) return false;

    out.write("RAD\nR~P\n", 8);

    std::vector<unsigned char> buf(IO_BUF_SIZE);
    bool hasCur = false;
    unsigned char cur = 0;
    uint64_t run = 0;
    uint64_t chunkBytes = 0;

    while (in) {
        size_t toRead = static_cast<size_t>(
            std::min<uint64_t>(static_cast<uint64_t>(IO_BUF_SIZE), CHUNK_SIZE - chunkBytes)
        );
        if (toRead == 0) {
            if (hasCur) { EmitRun64(out, cur, run); hasCur = false; run = 0; }
            EmitRP(out);
            chunkBytes = 0;
            continue;
        }

        in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(toRead));
        std::streamsize got = in.gcount();
        if (got <= 0) break;

        chunkBytes += static_cast<uint64_t>(got);

        for (std::streamsize i = 0; i < got; i++) {
            unsigned char b = buf[static_cast<size_t>(i)];
            if (!hasCur) { hasCur = true; cur = b; run = 1; continue; }
            if (b == cur && run < ~0ULL) {
                run++;
            } else {
                EmitRun64(out, cur, run);
                cur = b;
                run = 1;
            }
        }
    }
    if (hasCur) EmitRun64(out, cur, run);
    return static_cast<bool>(out);
}

bool CompressRADSparseFile(const fs::path& srcPath, const fs::path& outPath) {
    HANDLE hIn = CreateFileW(
        srcPath.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr
    );
    if (hIn == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER liSize{};
    if (!GetFileSizeEx(hIn, &liSize)) {
        CloseHandle(hIn);
        return false;
    }
    uint64_t totalSize = static_cast<uint64_t>(liSize.QuadPart);

    BY_HANDLE_FILE_INFORMATION fi{};
    bool isSparse = GetFileInformationByHandle(hIn, &fi) &&
                    ((fi.dwFileAttributes & FILE_ATTRIBUTE_SPARSE_FILE) != 0);
    if (!isSparse) {
        CloseHandle(hIn);
        return CompressRAD(srcPath, outPath);
    }

    std::ofstream out(outPath, std::ios::binary);
    if (!out) {
        CloseHandle(hIn);
        return false;
    }
    out.write("RAD\nR~P\n", 8);

    FILE_ALLOCATED_RANGE_BUFFER queryRange{};
    queryRange.FileOffset.QuadPart = 0;
    queryRange.Length.QuadPart = liSize.QuadPart;

    std::vector<FILE_ALLOCATED_RANGE_BUFFER> ranges(1024);
    std::vector<unsigned char> buf(IO_BUF_SIZE);
    uint64_t cursor = 0;

    for (;;) {
        DWORD bytesReturned = 0;
        BOOL ok = DeviceIoControl(
            hIn,
            FSCTL_QUERY_ALLOCATED_RANGES,
            &queryRange, sizeof(queryRange),
            ranges.data(), static_cast<DWORD>(ranges.size() * sizeof(FILE_ALLOCATED_RANGE_BUFFER)),
            &bytesReturned,
            nullptr
        );
        DWORD err = GetLastError();
        if (!ok && err != ERROR_MORE_DATA) {
            CloseHandle(hIn);
            return false;
        }

        DWORD count = bytesReturned / sizeof(FILE_ALLOCATED_RANGE_BUFFER);
        for (DWORD i = 0; i < count; i++) {
            uint64_t rOff = static_cast<uint64_t>(ranges[i].FileOffset.QuadPart);
            uint64_t rLen = static_cast<uint64_t>(ranges[i].Length.QuadPart);

            if (rOff > cursor) {
                EmitRun64(out, 0x00, rOff - cursor);
                EmitRP(out);
            }

            LARGE_INTEGER seekPos{};
            seekPos.QuadPart = static_cast<LONGLONG>(rOff);
            SetFilePointerEx(hIn, seekPos, nullptr, FILE_BEGIN);

            uint64_t remaining = rLen;
            bool hasCur = false;
            unsigned char cur = 0;
            uint64_t run = 0;
            while (remaining > 0) {
                DWORD toRead = static_cast<DWORD>(std::min<uint64_t>(IO_BUF_SIZE, remaining));
                DWORD got = 0;
                if (!ReadFile(hIn, buf.data(), toRead, &got, nullptr) || got == 0) break;
                remaining -= got;
                for (DWORD j = 0; j < got; j++) {
                    unsigned char b = buf[j];
                    if (!hasCur) { hasCur = true; cur = b; run = 1; continue; }
                    if (b == cur && run < ~0ULL) run++;
                    else { EmitRun64(out, cur, run); cur = b; run = 1; }
                }
            }
            if (hasCur) EmitRun64(out, cur, run);
            cursor = rOff + rLen;
        }

        if (ok || count == 0) break;
        queryRange.FileOffset.QuadPart = static_cast<LONGLONG>(cursor);
        queryRange.Length.QuadPart = static_cast<LONGLONG>(totalSize - cursor);
    }

    if (cursor < totalSize) {
        EmitRun64(out, 0x00, totalSize - cursor);
        EmitRP(out);
    }

    CloseHandle(hIn);
    return static_cast<bool>(out);
}

static bool CopyFileChunked(const fs::path& src, std::ofstream& out) {
    HANDLE hIn = CreateFileW(
        src.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr
    );
    if (hIn == INVALID_HANDLE_VALUE) return false;

    std::vector<char> buf(IO_BUF_SIZE);
    DWORD got = 0;
    BOOL ok = TRUE;
    while ((ok = ReadFile(hIn, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr)) != FALSE) {
        if (got == 0) break;
        out.write(buf.data(), got);
        if (!out) { ok = FALSE; break; }
    }
    CloseHandle(hIn);
    return ok != FALSE && static_cast<bool>(out);
}

bool CreateRawBlobForRAD(const fs::path& srcPath, const fs::path& tempPath) {
    std::error_code ec;
    if (fs::is_directory(srcPath, ec)) {
        std::ofstream out(tempPath, std::ios::binary);
        if (!out) return false;
        for (const auto& p : fs::recursive_directory_iterator(srcPath, ec)) {
            if (!p.is_regular_file(ec)) continue;
            fs::path relPath = fs::relative(p.path(), srcPath, ec);
            std::string rel = relPath.generic_string();
            if (rel.find("..") != std::string::npos) continue;
            uint32_t nl = static_cast<uint32_t>(rel.size());
            out.write(reinterpret_cast<const char*>(&nl), 4);
            out.write(rel.data(), nl);
            uint64_t fsz = static_cast<uint64_t>(fs::file_size(p.path(), ec));
            out.write(reinterpret_cast<const char*>(&fsz), 8);
            if (!CopyFileChunked(p.path(), out)) return false;
        }
        return static_cast<bool>(out);
    }
    return CopyFileChunked(srcPath, *std::make_unique<std::ofstream>(tempPath, std::ios::binary));
}

bool Find7zExe(std::wstring& outPath) {
    const wchar_t* paths[] = {
        L"C:\\Program Files\\7-Zip\\7z.exe",
        L"C:\\Program Files (x86)\\7-Zip\\7z.exe"
    };
    for (auto p : paths) {
        if (PathFileExistsW(p)) { outPath = p; return true; }
    }
    return false;
}

bool Create7zLZMA2(const std::wstring& srcPathW, const std::wstring& outPathW) {
    std::wstring sevenZip;
    if (!Find7zExe(sevenZip)) return false;
    std::error_code ec;
    std::wstring cmd = fs::is_directory(srcPathW, ec)
        ? (L"\"" + sevenZip + L"\" a -t7z -mx=9 -m0=lzma2 -y \"" + outPathW + L"\" \"" + srcPathW + L"\\*\"")
        : (L"\"" + sevenZip + L"\" a -t7z -mx=9 -m0=lzma2 -y \"" + outPathW + L"\" \"" + srcPathW + L"\"");

    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD exitCode = 1;
        GetExitCodeProcess(pi.hProcess, &exitCode);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        return exitCode == 0 && PathFileExistsW(outPathW.c_str());
    }
    return false;
}

#define ID_LISTVIEW 1001
#define ID_BTN_COMPRESS 1002
#define ID_EDIT_PATH 1005
#define ID_BTN_BROWSE 1006
#define ID_DLG_COMBO_EXT 2001
#define ID_DLG_EDIT_BYTES 2002
#define ID_DLG_MAKEZIP 2003
#define ID_DLG_CANCEL 2004
#define ID_DLG_CHECK_7Z 2005

HWND g_hListView = nullptr, g_hStatus = nullptr, g_hEditPath = nullptr;
wchar_t g_currentPath[MAX_PATH] = L"C:\\";
wchar_t g_selectedFull[MAX_PATH] = L"";
WNDPROC g_oldEditProc = nullptr;
HWND g_hDlg = nullptr, g_hDlgCombo = nullptr, g_hDlgBytes = nullptr, g_hDlgCheck7z = nullptr;

BOOL DoMakeZip(const wchar_t* src, const wchar_t* extType, DWORD /*bytes*/, BOOL use7zCompat) {
    wchar_t extLower[32];
    CopyWStr(extLower, 32, extType);
    CharLowerW(extLower);

    wchar_t outPathW[MAX_PATH];
    wsprintfW(outPathW, L"%s.%s", src, extLower);

    if (use7zCompat) {
        if (Create7zLZMA2(src, outPathW)) {
            uint64_t finalSz = static_cast<uint64_t>(fs::file_size(outPathW));
            wchar_t msg[1024];
            swprintf(msg, 1024, L"7z-Compatible LZMA2 Created:\n%s\nSize: %llu bytes", outPathW, static_cast<unsigned long long>(finalSz));
            MessageBoxW(g_hDlg, msg, L"Doorzip - 7z LZMA2 Mode", MB_OK);
            return TRUE;
        }
        MessageBoxW(g_hDlg, L"7-Zip not found at C:\\Program Files\\7-Zip\\7z.exe", L"Doorzip", MB_OK);
        return FALSE;
    }

    std::error_code ec;
    if (!fs::is_directory(src, ec)) {
        if (!CompressRADSparseFile(src, outPathW)) {
            MessageBoxW(g_hDlg, L"Failed RAD V5", L"Doorzip", MB_OK);
            return FALSE;
        }
    } else {
        wchar_t tempDir[MAX_PATH];
        GetTempPathW(MAX_PATH, tempDir);
        fs::path tempPath = fs::path(tempDir) / (L"Doorzip_" + std::to_wstring(GetTickCount64()) + L".bin");
        if (!CreateRawBlobForRAD(src, tempPath)) {
            MessageBoxW(g_hDlg, L"Failed blob", L"Doorzip", MB_OK);
            return FALSE;
        }
        if (!CompressRAD(tempPath, outPathW)) {
            MessageBoxW(g_hDlg, L"Failed RAD V5", L"Doorzip", MB_OK);
            fs::remove(tempPath, ec);
            return FALSE;
        }
        fs::remove(tempPath, ec);
    }

    uint64_t finalSz = static_cast<uint64_t>(fs::file_size(outPathW));
    wchar_t msg[1024];
    swprintf(msg, 1024, L"RAD Archive Created V5 (32-bit):\n%s\nFinal: %llu bytes\nChunk: 6.4 GB + R~P", outPathW, static_cast<unsigned long long>(finalSz));
    MessageBoxW(g_hDlg, msg, L"Doorzip - RAD Mode V5", MB_OK);
    return TRUE;
}

LRESULT CALLBACK CompressDlgProc(HWND hDlg, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            CreateWindowW(L"STATIC", L"Format:", WS_VISIBLE | WS_CHILD, 20, 20, 60, 20, hDlg, nullptr, nullptr, nullptr);
            g_hDlgCombo = CreateWindowExW(0, L"COMBOBOX", L"", WS_VISIBLE | WS_CHILD | CBS_DROPDOWNLIST | WS_VSCROLL, 90, 18, 180, 200, hDlg, (HMENU)ID_DLG_COMBO_EXT, nullptr, nullptr);
            for (const wchar_t* fmt : { L"Dzi", L"Zd", L"Dzz", L"Doorz", L"Zdd" }) {
                SendMessageW(g_hDlgCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(fmt));
            }
            SendMessageW(g_hDlgCombo, CB_SETCURSEL, 0, 0);
            CreateWindowW(L"STATIC", L"Bytes (min 166):", WS_VISIBLE | WS_CHILD, 20, 60, 110, 20, hDlg, nullptr, nullptr, nullptr);
            g_hDlgBytes = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"166", WS_VISIBLE | WS_CHILD | ES_NUMBER, 140, 58, 130, 24, hDlg, (HMENU)ID_DLG_EDIT_BYTES, nullptr, nullptr);
            g_hDlgCheck7z = CreateWindowExW(0, L"BUTTON", L"Compatible with 7z (LZMA2)", WS_VISIBLE | WS_CHILD | BS_AUTOCHECKBOX, 20, 95, 250, 20, hDlg, (HMENU)ID_DLG_CHECK_7Z, nullptr, nullptr);
            SendMessageW(g_hDlgCheck7z, BM_SETCHECK, BST_CHECKED, 0);
            CreateWindowW(L"STATIC", g_selectedFull, WS_VISIBLE | WS_CHILD | SS_PATHELLIPSIS, 20, 125, 270, 20, hDlg, nullptr, nullptr, nullptr);
            CreateWindowW(L"BUTTON", L"Make Archive", WS_VISIBLE | WS_CHILD | BS_DEFPUSHBUTTON, 30, 155, 110, 35, hDlg, (HMENU)ID_DLG_MAKEZIP, nullptr, nullptr);
            CreateWindowW(L"BUTTON", L"Cancel", WS_VISIBLE | WS_CHILD, 170, 155, 100, 35, hDlg, (HMENU)ID_DLG_CANCEL, nullptr, nullptr);
            break;
        }
        case WM_COMMAND: {
            int id = LOWORD(wParam);
            if (id == ID_DLG_MAKEZIP) {
                wchar_t ext[32] = L"Dzi";
                int sel = static_cast<int>(SendMessageW(g_hDlgCombo, CB_GETCURSEL, 0, 0));
                if (sel >= 0) SendMessageW(g_hDlgCombo, CB_GETLBTEXT, sel, reinterpret_cast<LPARAM>(ext));
                wchar_t sBytes[32];
                GetWindowTextW(g_hDlgBytes, sBytes, 32);
                DWORD b = static_cast<DWORD>(_wtoi(sBytes));
                BOOL compat = (SendMessageW(g_hDlgCheck7z, BM_GETCHECK, 0, 0) == BST_CHECKED);
                DoMakeZip(g_selectedFull, ext, b, compat);
                HWND parent = reinterpret_cast<HWND>(GetWindowLongPtrW(hDlg, GWLP_USERDATA));
                EnableWindow(parent, TRUE);
                DestroyWindow(hDlg);
                g_hDlg = nullptr;
            } else if (id == ID_DLG_CANCEL) {
                HWND parent = reinterpret_cast<HWND>(GetWindowLongPtrW(hDlg, GWLP_USERDATA));
                EnableWindow(parent, TRUE);
                DestroyWindow(hDlg);
                g_hDlg = nullptr;
            }
            break;
        }
        case WM_CLOSE: {
            HWND parent = reinterpret_cast<HWND>(GetWindowLongPtrW(hDlg, GWLP_USERDATA));
            EnableWindow(parent, TRUE);
            DestroyWindow(hDlg);
            g_hDlg = nullptr;
            break;
        }
        default:
            return DefWindowProcW(hDlg, msg, wParam, lParam);
    }
    return 0;
}

void ShowCompressDialog(HWND parent) {
    if (g_hDlg) { SetForegroundWindow(g_hDlg); return; }
    static bool registered = false;
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    if (!registered) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = CompressDlgProc;
        wc.hInstance = hInst;
        wc.lpszClassName = L"DoorzipCompressDlg";
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        RegisterClassW(&wc);
        registered = true;
    }
    g_hDlg = CreateWindowW(L"DoorzipCompressDlg", L"Compress - Doorzip",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        0, 0, 330, 250, parent, nullptr, hInst, nullptr);
    SetWindowLongPtrW(g_hDlg, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(parent));
    RECT pr{}, dr{};
    GetWindowRect(parent, &pr);
    GetWindowRect(g_hDlg, &dr);
    int x = pr.left + (pr.right - pr.left) / 2 - (dr.right - dr.left) / 2;
    int y = pr.top + (pr.bottom - pr.top) / 2 - (dr.bottom - dr.top) / 2;
    SetWindowPos(g_hDlg, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    EnableWindow(parent, FALSE);
}

void RefreshFileList() {
    ListView_DeleteAllItems(g_hListView);
    WIN32_FIND_DATAW fd;
    wchar_t search[MAX_PATH];
    wsprintfW(search, L"%s\\*", g_currentPath);
    HANDLE h = FindFirstFileW(search, &fd);
    if (h == INVALID_HANDLE_VALUE) return;

    int idx = 0;
    LVITEMW it{};
    it.mask = LVIF_TEXT;
    it.iItem = idx;
    it.pszText = const_cast<LPWSTR>(L"[..]");
    ListView_InsertItem(g_hListView, &it);
    idx++;

    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        it.iItem = idx;
        it.pszText = fd.cFileName;
        ListView_InsertItem(g_hListView, &it);
        bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (isDir) {
            ListView_SetItemText(g_hListView, idx, 1, const_cast<LPWSTR>(L"<DIR>"));
        } else {
            uint64_t sz = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
            wchar_t s[64];
            swprintf(s, 64, L"%llu KB", static_cast<unsigned long long>(sz / 1024ULL));
            ListView_SetItemText(g_hListView, idx, 1, s);
        }
        idx++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

void NavigateToTypedPath() {
    wchar_t typed[MAX_PATH];
    GetWindowTextW(g_hEditPath, typed, MAX_PATH);
    PathRemoveBlanksW(typed);
    size_t tlen = wcslen(typed);
    if (tlen > 3 && typed[tlen - 1] == L'\\') typed[tlen - 1] = 0;
    if (!PathFileExistsW(typed)) {
        MessageBoxW(nullptr, typed, L"Folder not found", MB_OK);
        return;
    }
    CopyWStr(g_currentPath, MAX_PATH, typed);
    SetWindowTextW(g_hEditPath, g_currentPath);
    RefreshFileList();
}

LRESULT CALLBACK EditSubclassProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_KEYDOWN && wParam == VK_RETURN) { NavigateToTypedPath(); return 0; }
    return CallWindowProcW(g_oldEditProc, hWnd, msg, wParam, lParam);
}

LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            InitCommonControls();
            g_hListView = CreateWindowExW(0, WC_LISTVIEWW, L"", WS_VISIBLE | WS_CHILD | LVS_REPORT | LVS_SINGLESEL | WS_BORDER, 10, 10, 760, 400, hWnd, reinterpret_cast<HMENU>(ID_LISTVIEW), GetModuleHandleW(nullptr), nullptr);
            ListView_SetExtendedListViewStyle(g_hListView, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);
            LVCOLUMNW col{};
            col.mask = LVCF_TEXT | LVCF_WIDTH;
            col.cx = 600; col.pszText = const_cast<LPWSTR>(L"Name"); ListView_InsertColumn(g_hListView, 0, &col);
            col.cx = 150; col.pszText = const_cast<LPWSTR>(L"Size"); ListView_InsertColumn(g_hListView, 1, &col);
            g_hEditPath = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", g_currentPath, WS_VISIBLE | WS_CHILD | ES_AUTOHSCROLL, 10, 420, 550, 30, hWnd, reinterpret_cast<HMENU>(ID_EDIT_PATH), GetModuleHandleW(nullptr), nullptr);
            g_oldEditProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(g_hEditPath, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(EditSubclassProc)));
            CreateWindowW(L"BUTTON", L"Browse...", WS_VISIBLE | WS_CHILD, 570, 420, 90, 30, hWnd, reinterpret_cast<HMENU>(ID_BTN_BROWSE), nullptr, nullptr);
            CreateWindowW(L"BUTTON", L"Compress", WS_VISIBLE | WS_CHILD | BS_DEFPUSHBUTTON, 670, 420, 100, 30, hWnd, reinterpret_cast<HMENU>(ID_BTN_COMPRESS), nullptr, nullptr);
            g_hStatus = CreateWindowW(L"STATIC", L"Ready - V5 32-bit (6.4 GB Chunks + R~P)", WS_VISIBLE | WS_CHILD, 10, 460, 760, 20, hWnd, nullptr, nullptr, nullptr);
            RefreshFileList();
            break;
        }
        case WM_COMMAND: {
            int id = LOWORD(wParam);
            if (id == ID_BTN_BROWSE) {
                BROWSEINFOW bi{}; bi.hwndOwner = hWnd; bi.lpszTitle = L"Select folder"; bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
                LPITEMIDLIST p = SHBrowseForFolderW(&bi);
                if (p) {
                    SHGetPathFromIDListW(p, g_currentPath);
                    SetWindowTextW(g_hEditPath, g_currentPath);
                    RefreshFileList();
                    CoTaskMemFree(p);
                }
            } else if (id == ID_BTN_COMPRESS) {
                int sel = ListView_GetNextItem(g_hListView, -1, LVNI_SELECTED);
                if (sel <= 0) { MessageBoxW(hWnd, L"Select a file first!", L"Doorzip", MB_OK); break; }
                wchar_t n[MAX_PATH];
                ListView_GetItemText(g_hListView, sel, 0, n, MAX_PATH);
                wsprintfW(g_selectedFull, L"%s\\%s", g_currentPath, n);
                ShowCompressDialog(hWnd);
            }
            break;
        }
        case WM_NOTIFY: {
            LPNMHDR hdr = reinterpret_cast<LPNMHDR>(lParam);
            if (hdr->idFrom == ID_LISTVIEW && hdr->code == NM_DBLCLK) {
                int sel = ListView_GetNextItem(g_hListView, -1, LVNI_SELECTED);
                if (sel < 0) break;
                wchar_t n[MAX_PATH];
                ListView_GetItemText(g_hListView, sel, 0, n, MAX_PATH);
                if (!wcscmp(n, L"[..]")) {
                    PathRemoveFileSpecW(g_currentPath);
                    if (!wcslen(g_currentPath)) CopyWStr(g_currentPath, MAX_PATH, L"C:\\");
                } else {
                    wchar_t np[MAX_PATH];
                    wsprintfW(np, L"%s\\%s", g_currentPath, n);
                    if (PathIsDirectoryW(np)) CopyWStr(g_currentPath, MAX_PATH, np);
                }
                SetWindowTextW(g_hEditPath, g_currentPath);
                RefreshFileList();
            }
            break;
        }
        case WM_DESTROY:
            PostQuitMessage(0);
            break;
        default:
            return DefWindowProcW(hWnd, msg, wParam, lParam);
    }
    return 0;
}

int WINAPI wWinMain(HINSTANCE hI, HINSTANCE, LPWSTR, int nCmd) {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hI;
    wc.lpszClassName = L"Doorzip32Class";
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    HWND w = CreateWindowW(wc.lpszClassName, L"Doorzip Manager 32-bit (V5 RAD 64-bit)", WS_OVERLAPPEDWINDOW, 0, 0, 800, 540, nullptr, nullptr, hI, nullptr);
    ShowWindow(w, nCmd);
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (SUCCEEDED(hr)) CoUninitialize();
    return 0;
}