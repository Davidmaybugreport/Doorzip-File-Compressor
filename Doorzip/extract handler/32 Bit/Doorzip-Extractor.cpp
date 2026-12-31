#define UNICODE
#define _UNICODE
#define NOMINMAX
#include <windows.h>
#include <winioctl.h>
#include <commctrl.h>
#include <shlwapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <fstream>
#include <vector>
#include <string>
#include <cstring>
#include <cwchar>
#include <cstdint>
#include <algorithm>
#include <filesystem>

namespace fs = std::filesystem;

#if defined(_MSC_VER)
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#endif

// 32-bit safe buffer (16 MB avoids 32-bit virtual address fragmentation)
static constexpr size_t IO_BUF_SIZE = 16ULL * 1024ULL * 1024ULL;
static constexpr uint64_t SPARSE_ZERO_THRESHOLD = 1024ULL * 1024ULL; // 1 MB

static void CopyWStr(wchar_t* dst, size_t cap, const wchar_t* src) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = L'\0'; return; }
    std::wcsncpy(dst, src, cap - 1);
    dst[cap - 1] = L'\0';
}

static bool MarkSparse(HANDLE hFile, bool& markedSparse) {
    if (markedSparse) return true;
    DWORD br = 0;
    FILE_SET_SPARSE_BUFFER ssb{};
    ssb.SetSparse = TRUE;
    if (DeviceIoControl(hFile, FSCTL_SET_SPARSE, &ssb, sizeof(ssb), nullptr, 0, &br, nullptr)) {
        markedSparse = true;
        return true;
    }
    return false;
}

static bool WriteZeroRange(HANDLE hFile, uint64_t offset, uint64_t length, bool& markedSparse) {
    if (length == 0) return true;

    if (length >= 1024ULL * 1024ULL * 1024ULL && MarkSparse(hFile, markedSparse)) {
        FILE_ZERO_DATA_INFORMATION fz{};
        fz.FileOffset.QuadPart = static_cast<LONGLONG>(offset);
        fz.BeyondFinalZero.QuadPart = static_cast<LONGLONG>(offset + length);
        DWORD br = 0;
        if (DeviceIoControl(hFile, FSCTL_SET_ZERO_DATA, &fz, sizeof(fz), nullptr, 0, &br, nullptr)) {
            LARGE_INTEGER endPos{};
            endPos.QuadPart = static_cast<LONGLONG>(offset + length);
            SetFilePointerEx(hFile, endPos, nullptr, FILE_BEGIN);
            SetEndOfFile(hFile);
            return true;
        }
    }

    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(hFile, pos, nullptr, FILE_BEGIN)) return false;

    std::vector<char> zeros(4ULL * 1024ULL * 1024ULL, 0);
    uint64_t left = length;
    while (left > 0) {
        DWORD toWrite = static_cast<DWORD>(std::min<uint64_t>(zeros.size(), left));
        DWORD written = 0;
        if (!WriteFile(hFile, zeros.data(), toWrite, &written, nullptr) || written != toWrite) {
            return false;
        }
        left -= written;
    }
    return true;
}

static bool WriteByteRun64(HANDLE hFile, uint64_t& cursor, unsigned char b, uint64_t run, bool& markedSparse) {
    if (run == 0) return true;

    if (b == 0x00 && run >= SPARSE_ZERO_THRESHOLD) {
        if (!WriteZeroRange(hFile, cursor, run, markedSparse)) return false;
        cursor += run;
        return true;
    }

    LARGE_INTEGER pos{};
    pos.QuadPart = static_cast<LONGLONG>(cursor);
    if (!SetFilePointerEx(hFile, pos, nullptr, FILE_BEGIN)) return false;

    std::vector<char> buf(4ULL * 1024ULL * 1024ULL, static_cast<char>(b));
    uint64_t left = run;
    while (left > 0) {
        DWORD toWrite = static_cast<DWORD>(std::min<uint64_t>(buf.size(), left));
        DWORD written = 0;
        if (!WriteFile(hFile, buf.data(), toWrite, &written, nullptr) || written != toWrite) {
            return false;
        }
        left -= written;
        cursor += written;
    }
    return true;
}

bool PickFolderModern(HWND hWnd, const wchar_t* title, wchar_t* outPath) {
    IFileDialog* pfd = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&pfd));
    if (FAILED(hr) || !pfd) return false;
    DWORD opts = 0;
    pfd->GetOptions(&opts);
    pfd->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    pfd->SetTitle(title);
    hr = pfd->Show(hWnd);
    if (SUCCEEDED(hr)) {
        IShellItem* psi = nullptr;
        hr = pfd->GetResult(&psi);
        if (SUCCEEDED(hr) && psi) {
            PWSTR pszPath = nullptr;
            hr = psi->GetDisplayName(SIGDN_FILESYSPATH, &pszPath);
            if (SUCCEEDED(hr) && pszPath) {
                CopyWStr(outPath, MAX_PATH, pszPath);
                CoTaskMemFree(pszPath);
                psi->Release();
                pfd->Release();
                return true;
            }
            psi->Release();
        }
    }
    pfd->Release();
    return false;
}

bool DecompressRAD(const fs::path& inPath, const fs::path& outPath) {
    std::ifstream in(inPath, std::ios::binary);
    if (!in) return false;

    char magic[8]{};
    in.read(magic, 8);
    if (in.gcount() != 8 || std::memcmp(magic, "RAD\nR~P\n", 8) != 0) {
        in.clear();
        in.seekg(0);
        char oldMagic[3]{};
        in.read(oldMagic, 3);
        if (in.gcount() != 3 || std::memcmp(oldMagic, "RAD", 3) != 0) return false;
    }

    HANDLE hOut = CreateFileW(
        outPath.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr
    );
    if (hOut == INVALID_HANDLE_VALUE) return false;

    std::vector<unsigned char> inBuf(IO_BUF_SIZE);
    uint64_t cursor = 0;
    bool markedSparse = false;

    int state = 0;
    unsigned char runByte = 0;
    unsigned char countBuf[8]{};
    int countGot = 0;

    auto flushByte = [&](unsigned char b) -> bool {
        return WriteByteRun64(hOut, cursor, b, 1ULL, markedSparse);
    };

    while (in) {
        in.read(reinterpret_cast<char*>(inBuf.data()), static_cast<std::streamsize>(inBuf.size()));
        std::streamsize got = in.gcount();
        if (got <= 0) break;

        for (std::streamsize idx = 0; idx < got; idx++) {
            unsigned char b = inBuf[static_cast<size_t>(idx)];
            if (state == 0) {
                if (b == 'R') state = 1;
                else if (!flushByte(b)) { CloseHandle(hOut); return false; }
            } else if (state == 1) {
                if (b == 'R') {
                    if (!flushByte('R')) { CloseHandle(hOut); return false; }
                    state = 0;
                } else if (b == 'A') {
                    state = 2;
                } else if (b == '~') {
                    state = 8; // Expect 'P' for R~P chunk marker
                } else {
                    if (!flushByte('R') || !flushByte(b)) { CloseHandle(hOut); return false; }
                    state = 0;
                }
            } else if (state == 2) {
                runByte = b;
                state = 3;
            } else if (state == 3) {
                if (b == 'D') {
                    state = 4;
                    countGot = 0;
                } else {
                    if (!flushByte('R') || !flushByte('A') || !flushByte(runByte) || !flushByte(b)) {
                        CloseHandle(hOut);
                        return false;
                    }
                    state = 0;
                }
            } else if (state == 4) {
                countBuf[countGot++] = b;
                if (countGot == 8) {
                    uint64_t run64 = 0;
                    std::memcpy(&run64, countBuf, 8);
                    if (!WriteByteRun64(hOut, cursor, runByte, run64, markedSparse)) {
                        CloseHandle(hOut);
                        return false;
                    }
                    state = 0;
                }
            } else if (state == 8) {
                if (b == 'P') {
                    state = 0; // Consume R~P marker
                } else {
                    if (!flushByte('R') || !flushByte('~') || !flushByte(b)) {
                        CloseHandle(hOut);
                        return false;
                    }
                    state = 0;
                }
            }
        }
    }

    bool ok = true;
    if (state == 1) ok = flushByte('R');
    else if (state == 2) ok = flushByte('R') && flushByte('A');
    else if (state == 3) ok = flushByte('R') && flushByte('A') && flushByte(runByte);
    else if (state == 8) ok = flushByte('R') && flushByte('~');
    else if (state == 4) ok = false;

    CloseHandle(hOut);
    return ok;
}

bool UnpackBlob(const fs::path& blobPath, const fs::path& destDir, const std::wstring& fallbackName) {
    std::ifstream in(blobPath, std::ios::binary);
    if (!in) return false;

    uint32_t peekNl = 0;
    in.read(reinterpret_cast<char*>(&peekNl), 4);
    bool looksLikeBlob = (in.gcount() == 4 && peekNl > 0 && peekNl <= 1024);
    if (looksLikeBlob) {
        std::vector<char> peek(peekNl);
        in.read(peek.data(), peekNl);
        if (static_cast<size_t>(in.gcount()) != peekNl) looksLikeBlob = false;
        else {
            for (char c : peek) {
                if (c == '\0') { looksLikeBlob = false; break; }
            }
        }
    }

    in.clear();
    in.seekg(0);

    std::error_code ec;
    if (!looksLikeBlob) {
        fs::path target = destDir / fs::path(fallbackName);
        fs::create_directories(target.parent_path(), ec);
        std::ofstream out(target, std::ios::binary);
        if (!out) return false;
        std::vector<char> buf(IO_BUF_SIZE);
        while (in) {
            in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
            std::streamsize got = in.gcount();
            if (got > 0) out.write(buf.data(), got);
            if (got <= 0) break;
        }
        return static_cast<bool>(out);
    }

    bool unpackedAny = false;
    std::vector<char> buf(IO_BUF_SIZE);
    while (true) {
        uint32_t nl = 0;
        in.read(reinterpret_cast<char*>(&nl), 4);
        if (in.gcount() != 4 || nl == 0 || nl > 1024) break;
        std::string rel(nl, '\0');
        in.read(rel.data(), nl);
        if (static_cast<size_t>(in.gcount()) != nl) break;
        if (rel.find("..") != std::string::npos) return false;
        if (!rel.empty() && (rel[0] == '/' || rel[0] == '\\' || (rel.size() > 1 && rel[1] == ':'))) return false;

        uint64_t fsz = 0;
        in.read(reinterpret_cast<char*>(&fsz), 8);
        if (in.gcount() != 8) break;

        fs::path targetPath = destDir / fs::path(rel);
        fs::create_directories(targetPath.parent_path(), ec);
        if (ec) return false;

        std::ofstream out(targetPath, std::ios::binary);
        if (!out) return false;
        uint64_t left = fsz;
        bool ok = true;
        while (left > 0) {
            size_t toRead = static_cast<size_t>(std::min<uint64_t>(buf.size(), left));
            in.read(buf.data(), static_cast<std::streamsize>(toRead));
            if (static_cast<size_t>(in.gcount()) != toRead) { ok = false; break; }
            out.write(buf.data(), static_cast<std::streamsize>(toRead));
            left -= toRead;
        }
        out.close();
        if (!ok) return false;
        unpackedAny = true;
        if (in.eof() || in.peek() == EOF) break;
    }
    return unpackedAny;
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

bool Extract7zArchive(const std::wstring& archivePath, const std::wstring& destDir) {
    std::wstring sevenZip;
    if (!Find7zExe(sevenZip)) return false;
    std::wstring cmd = L"\"" + sevenZip + L"\" x -y \"" + archivePath + L"\" -o\"" + destDir + L"\"";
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
        return exitCode == 0;
    }
    return false;
}

bool ExtractArchive(const std::wstring& archivePath, const std::wstring& destDir) {
    std::wstring stem = fs::path(archivePath).stem().wstring();
    fs::path finalDest = fs::path(destDir) / fs::path(stem);
    std::error_code ec;

    {
        std::ifstream in(archivePath, std::ios::binary);
        if (in) {
            char magic[6]{};
            in.read(magic, 6);
            if (in.gcount() == 6 && std::memcmp(magic, "7z\xBC\xAF\x27\x1C", 6) == 0) {
                fs::create_directories(finalDest, ec);
                return Extract7zArchive(archivePath, finalDest.wstring());
            }
        }
    }

    wchar_t tempDir[MAX_PATH];
    GetTempPathW(MAX_PATH, tempDir);
    fs::path tempBlob = fs::path(tempDir) / (L"DoorzipUnpack_" + std::to_wstring(GetTickCount64()) + L".bin");
    fs::path tempDest = finalDest.wstring() + L"_TEMP_EXTRACT";

    fs::remove_all(tempDest, ec);
    fs::create_directories(tempDest, ec);

    bool success = false;
    if (DecompressRAD(archivePath, tempBlob)) {
        success = UnpackBlob(tempBlob, tempDest, stem);
        fs::remove(tempBlob, ec);
    }
    if (success) {
        fs::remove_all(finalDest, ec);
        fs::rename(tempDest, finalDest, ec);
        if (ec) {
            fs::create_directories(finalDest, ec);
            fs::copy(tempDest, finalDest, fs::copy_options::recursive, ec);
            fs::remove_all(tempDest, ec);
            success = !ec;
        }
        return success;
    }

    fs::remove_all(tempDest, ec);
    return Extract7zArchive(archivePath, finalDest.wstring());
}

#define ID_LISTVIEW 1001
#define ID_EDIT_PATH 1005
#define ID_BTN_BROWSE 1006
#define ID_BTN_EXTRACT 1007

HWND g_hListView = nullptr, g_hStatus = nullptr, g_hEditPath = nullptr;
wchar_t g_currentPath[MAX_PATH] = L"C:\\";
WNDPROC g_oldEditProc = nullptr;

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
            g_hListView = CreateWindowExW(0, WC_LISTVIEWW, L"", WS_VISIBLE | WS_CHILD | LVS_REPORT | LVS_SINGLESEL | WS_BORDER, 10, 10, 760, 370, hWnd, reinterpret_cast<HMENU>(ID_LISTVIEW), GetModuleHandleW(nullptr), nullptr);
            ListView_SetExtendedListViewStyle(g_hListView, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);
            LVCOLUMNW col{};
            col.mask = LVCF_TEXT | LVCF_WIDTH;
            col.cx = 600; col.pszText = const_cast<LPWSTR>(L"Name"); ListView_InsertColumn(g_hListView, 0, &col);
            col.cx = 150; col.pszText = const_cast<LPWSTR>(L"Size"); ListView_InsertColumn(g_hListView, 1, &col);
            g_hEditPath = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", g_currentPath, WS_VISIBLE | WS_CHILD | ES_AUTOHSCROLL, 10, 395, 450, 28, hWnd, reinterpret_cast<HMENU>(ID_EDIT_PATH), GetModuleHandleW(nullptr), nullptr);
            g_oldEditProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(g_hEditPath, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(EditSubclassProc)));
            CreateWindowW(L"BUTTON", L"Browse...", WS_VISIBLE | WS_CHILD, 470, 394, 90, 30, hWnd, reinterpret_cast<HMENU>(ID_BTN_BROWSE), nullptr, nullptr);
            CreateWindowW(L"BUTTON", L"Extract", WS_VISIBLE | WS_CHILD | BS_DEFPUSHBUTTON, 570, 394, 190, 30, hWnd, reinterpret_cast<HMENU>(ID_BTN_EXTRACT), nullptr, nullptr);
            g_hStatus = CreateWindowW(L"STATIC", L"Doorzip Extractor 32-bit V5 - RAD 64-bit + R~P + Sparse", WS_VISIBLE | WS_CHILD, 10, 435, 760, 20, hWnd, nullptr, nullptr, nullptr);
            RefreshFileList();
            break;
        }
        case WM_COMMAND: {
            int id = LOWORD(wParam);
            if (id == ID_BTN_BROWSE) {
                wchar_t picked[MAX_PATH] = L"";
                if (PickFolderModern(hWnd, L"Select folder", picked)) {
                    CopyWStr(g_currentPath, MAX_PATH, picked);
                    SetWindowTextW(g_hEditPath, g_currentPath);
                    RefreshFileList();
                }
            } else if (id == ID_BTN_EXTRACT) {
                int sel = ListView_GetNextItem(g_hListView, -1, LVNI_SELECTED);
                if (sel <= 0) { MessageBoxW(hWnd, L"Select an archive file first!", L"Doorzip Extractor", MB_OK); break; }
                wchar_t n[MAX_PATH];
                ListView_GetItemText(g_hListView, sel, 0, n, MAX_PATH);
                wchar_t fullPath[MAX_PATH];
                wsprintfW(fullPath, L"%s\\%s", g_currentPath, n);
                wchar_t destDir[MAX_PATH] = L"";
                if (PickFolderModern(hWnd, L"Select Extraction Destination Folder", destDir)) {
                    if (ExtractArchive(fullPath, destDir)) {
                        MessageBoxW(hWnd, L"Extraction successful!", L"Doorzip Extractor", MB_OK);
                    } else {
                        MessageBoxW(hWnd, L"Extraction FAILED. Archive is invalid, corrupted, or uses an unsupported format.", L"Doorzip Extractor", MB_OK | MB_ICONERROR);
                    }
                }
            }
            break;
        }
        case WM_NOTIFY: {
            LPNMHDR hdr = reinterpret_cast<LPNMHDR>(lParam);
            if (hdr->idFrom == ID_LISTVIEW && hdr->code == NM_DBLCLK) {
                int sel = ListView_GetNextItem(g_hListView, -1, LVNI_SELECTED);
                if (sel >= 0) {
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
    wc.lpszClassName = L"DoorzipExtractor32Class";
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    HWND w = CreateWindowW(wc.lpszClassName, L"Doorzip Extractor 32-bit (V5 RAD 64-bit)", WS_OVERLAPPEDWINDOW, 0, 0, 800, 500, nullptr, nullptr, hI, nullptr);
    ShowWindow(w, nCmd);
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (SUCCEEDED(hr)) CoUninitialize();
    return 0;
}