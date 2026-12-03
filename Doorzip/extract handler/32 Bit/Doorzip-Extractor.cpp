#define UNICODE
#define _UNICODE
#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <shlwapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <iostream>
#include <fstream>
#include <vector>
#include <string>
#include <cstring>
#include <algorithm>
#include <filesystem>
namespace fs = std::filesystem;
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "ole32.lib")

static constexpr size_t CHUNK_SIZE = 1024 * 1024; // 1 MB

bool PickFolderModern(HWND hWnd, const wchar_t* title, wchar_t* outPath){
    IFileDialog* pfd = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, NULL, CLSCTX_ALL, IID_PPV_ARGS(&pfd));
    if(FAILED(hr) || !pfd) return false;
    DWORD opts = 0;
    pfd->GetOptions(&opts);
    pfd->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    pfd->SetTitle(title);
    hr = pfd->Show(hWnd);
    if(SUCCEEDED(hr)){
        IShellItem* psi = nullptr;
        hr = pfd->GetResult(&psi);
        if(SUCCEEDED(hr) && psi){
            PWSTR pszPath = nullptr;
            hr = psi->GetDisplayName(SIGDN_FILESYSPATH, &pszPath);
            if(SUCCEEDED(hr) && pszPath){
                wcscpy_s(outPath, MAX_PATH, pszPath);
                CoTaskMemFree(pszPath);
                psi->Release();
                pfd->Release();
                return true;
            }
            if(psi) psi->Release();
        }
    }
    pfd->Release();
    return false;
}

// ---- V4: Fully chunked RAD decompressor ----
// Format: RAD\nR~P\n + stream
//  RR = literal 'R'
//  R A <byte> D <uint32 run> = repeat <byte> <run> times
//  else = literal byte
// State machine so a run can split across chunk boundaries
bool DecompressRAD(const std::string& inPath, const std::string& outPath){
    std::ifstream in(inPath, std::ios::binary);
    if(!in) return false;
    char magic[8];
    in.read(magic, 8);
    if(in.gcount() != 8 || memcmp(magic, "RAD\nR~P\n", 8) != 0){
        // Legacy: old file with just "RAD" header
        in.clear(); in.seekg(0);
        char oldMagic[3];
        in.read(oldMagic, 3);
        if(in.gcount() != 3 || memcmp(oldMagic, "RAD", 3) != 0) return false;
    }
    std::ofstream out(outPath, std::ios::binary);
    if(!out) return false;

    std::vector<unsigned char> inBuf(CHUNK_SIZE);
    std::vector<char> outBuf(CHUNK_SIZE, 0);

    // State: 0=normal, 1=saw 'R', 2=saw 'R','A', 3=saw 'R','A',<byte>, 4=saw 'R','A',<byte>,'D' + reading count
    int state = 0;
    unsigned char runByte = 0;
    unsigned char countBuf[4] = {0};
    int countGot = 0;

    auto WriteRun = [&](unsigned char b, uint32_t run) -> bool {
        memset(outBuf.data(), b, outBuf.size());
        uint32_t left = run;
        while(left > 0){
            size_t toWrite = left > outBuf.size() ? outBuf.size() : left;
            out.write(outBuf.data(), toWrite);
            if(!out) return false;
            left -= (uint32_t)toWrite;
        }
        return true;
    };

    while(in){
        in.read((char*)inBuf.data(), (std::streamsize)inBuf.size());
        std::streamsize got = in.gcount();
        if(got <= 0) break;
        for(std::streamsize idx = 0; idx < got; idx++){
            unsigned char b = inBuf[(size_t)idx];
            if(state == 0){
                if(b == 'R') state = 1;
                else out.put((char)b);
            }
            else if(state == 1){
                if(b == 'R'){ out.put('R'); state = 0; } // RR = literal R
                else if(b == 'A') state = 2;
                else { out.put('R'); out.put((char)b); state = 0; } // lone R + other = literal
            }
            else if(state == 2){
                runByte = b; state = 3;
            }
            else if(state == 3){
                if(b == 'D'){ state = 4; countGot = 0; }
                else {
                    // Not a real run: was R A <byte> <not D>
                    // Emit what we consumed as literals: R A runByte b
                    out.put('R'); out.put('A'); out.put((char)runByte); out.put((char)b);
                    state = 0;
                }
            }
            else if(state == 4){
                countBuf[countGot++] = b;
                if(countGot == 4){
                    uint32_t run = 0; memcpy(&run, countBuf, 4);
                    if(!WriteRun(runByte, run)) return false;
                    state = 0;
                }
            }
        }
    }
    // Trailing incomplete 'R' at EOF = literal R
    if(state == 1) out.put('R');
    else if(state == 2){ out.put('R'); out.put('A'); }
    else if(state == 3){ out.put('R'); out.put('A'); out.put((char)runByte); }
    // state==4 with partial count = truncated file, treat as failure
    if(state == 4) return false;
    return (bool)out;
}

// V4: Chunked blob unpack + single-file fallback
bool UnpackBlob(const std::string& blobPath, const std::wstring& destDir, const std::wstring& fallbackName){
    std::ifstream in(blobPath, std::ios::binary);
    if(!in) return false;

    // Peek: is this a real blob? First 4 bytes = name length, must be sane
    uint32_t peekNl = 0;
    in.read((char*)&peekNl, 4);
    if(in.gcount() != 4){
        return false; // empty blob
    }
    // If it doesn't look like a blob header, it's a SINGLE FILE (compressor just copied it)
    // Blob header: nl 1..1024 + rel path must be printable / no NULs in first bytes
    bool looksLikeBlob = (peekNl > 0 && peekNl <= 1024);
    if(looksLikeBlob){
        // Peek the name to validate further
        std::vector<char> peek(peekNl);
        in.read(peek.data(), peekNl);
        if((size_t)in.gcount() != peekNl) looksLikeBlob = false;
        else {
            for(char c : peek){ if(c == '\0'){ looksLikeBlob = false; break; } }
        }
    }
    in.clear(); in.seekg(0);

    if(!looksLikeBlob){
        // SINGLE FILE MODE: whole blob is just the file content
        fs::path target = fs::path(destDir) / fs::path(fallbackName);
        std::error_code ec;
        fs::create_directories(target.parent_path(), ec);
        std::ofstream out(target, std::ios::binary);
        if(!out) return false;
        std::vector<char> buf(CHUNK_SIZE);
        while(in){
            in.read(buf.data(), (std::streamsize)buf.size());
            std::streamsize got = in.gcount();
            if(got > 0) out.write(buf.data(), got);
            if(got <= 0) break;
        }
        return (bool)out;
    }

    // MULTI-FILE BLOB MODE
    bool unpackedAny = false;
    std::vector<char> buf(CHUNK_SIZE);
    while(true){
        uint32_t nl=0;
        in.read((char*)&nl,4);
        if(in.gcount()!=4) break;
        if(nl==0 || nl>1024) break;

        std::string rel(nl,'\0');
        in.read(rel.data(), nl);
        if((size_t)in.gcount()!=nl) break;

        if(rel.find("..") != std::string::npos) return false;
        if(!rel.empty() && (rel[0]=='/' || rel[0]=='\\' || rel[1]==':')) return false;
        if(rel.empty()) return false;

        uint64_t fsz=0;
        in.read((char*)&fsz,8);
        if(in.gcount()!=8) break;
        if(fsz > (uint64_t)500ULL * 1024 * 1024 * 1024) return false;

        fs::path targetPath = fs::path(destDir) / fs::path(rel);
        std::error_code ec;
        fs::create_directories(targetPath.parent_path(), ec);
        if(ec) return false;

        std::ofstream out(targetPath, std::ios::binary);
        if(!out) return false;

        uint64_t left = fsz;
        bool ok = true;
        while(left > 0){
            size_t toRead = left > buf.size() ? buf.size() : (size_t)left;
            in.read(buf.data(), toRead);
            if((size_t)in.gcount()!=toRead){ ok = false; break; }
            out.write(buf.data(), toRead);
            left -= toRead;
        }
        out.close();
        if(!ok) return false;
        unpackedAny = true;
        if(in.eof()) break;
        if(in.peek() == EOF) break;
    }
    return unpackedAny;
}

bool Find7zExe(std::wstring& outPath){
    const wchar_t* paths[] = { L"C:\\Program Files\\7-Zip\\7z.exe", L"C:\\Program Files (x86)\\7-Zip\\7z.exe" };
    for(auto p: paths){ if(PathFileExistsW(p)){ outPath=p; return true; } }
    return false;
}

bool Extract7zArchive(const std::wstring& archivePath, const std::wstring& destDir){
    std::wstring sevenZip; if(!Find7zExe(sevenZip)) return false;
    std::wstring cmd = L"\"" + sevenZip + L"\" x -y \"" + archivePath + L"\" -o\"" + destDir + L"\"";
    STARTUPINFOW si={0}; si.cb=sizeof(si); PROCESS_INFORMATION pi={0};
    si.dwFlags=STARTF_USESHOWWINDOW; si.wShowWindow=SW_HIDE;
    std::wstring cmdCopy=cmd;
    if(CreateProcessW(NULL, cmdCopy.data(), NULL,NULL,FALSE,CREATE_NO_WINDOW,NULL,NULL,&si,&pi)){
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD exitCode=0; GetExitCodeProcess(pi.hProcess,&exitCode);
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
        return exitCode==0;
    }
    return false;
}

bool ExtractArchive(const std::wstring& archivePath, const std::wstring& destDir){
    std::wstring stem = fs::path(archivePath).stem().wstring();
    std::wstring finalDest = (fs::path(destDir) / fs::path(stem)).wstring();

    {
        std::ifstream in(archivePath, std::ios::binary);
        if(in){
            char magic[6]={0}; in.read(magic,6); in.close();
            if(memcmp(magic, "7z\xBC\xAF\x27\x1C", 6)==0){
                fs::create_directories(finalDest);
                return Extract7zArchive(archivePath, finalDest);
            }
        }
    }

    char archiveA[MAX_PATH]; WideCharToMultiByte(CP_UTF8,0,archivePath.c_str(),-1,archiveA,MAX_PATH,nullptr,nullptr);
    wchar_t tempPathW[MAX_PATH]; GetTempPathW(MAX_PATH,tempPathW);
    wchar_t tempW[MAX_PATH]; wsprintfW(tempW,L"%sDoorzipUnpack_%lu.bin",tempPathW,GetTickCount());
    char tempA[MAX_PATH]; WideCharToMultiByte(CP_UTF8,0,tempW,-1,tempA,MAX_PATH,nullptr,nullptr);

    std::wstring tempDest = finalDest + L"_TEMP_EXTRACT";
    std::error_code ec;
    fs::remove_all(tempDest, ec);
    fs::create_directories(tempDest);

    bool success = false;
    if(DecompressRAD(archiveA, tempA)){
        success = UnpackBlob(tempA, tempDest, stem);
        fs::remove(tempA);
    }

    if(success){
        fs::remove_all(finalDest, ec);
        fs::rename(tempDest, finalDest, ec);
        if(ec){
            fs::create_directories(finalDest);
            fs::copy(tempDest, finalDest, fs::copy_options::recursive, ec);
            fs::remove_all(tempDest, ec);
            success = !ec;
        }
        return success;
    } else {
        fs::remove_all(tempDest, ec);
        if(Extract7zArchive(archivePath, finalDest)) return true;
        return false;
    }
}

#define ID_LISTVIEW 1001
#define ID_EDIT_PATH 1005
#define ID_BTN_BROWSE 1006
#define ID_BTN_EXTRACT 1007

HWND g_hListView,g_hStatus,g_hEditPath;
wchar_t g_currentPath[MAX_PATH]=L"C:\\";
WNDPROC g_oldEditProc=nullptr;

void RefreshFileList(){
    ListView_DeleteAllItems(g_hListView);
    WIN32_FIND_DATAW fd; wchar_t search[MAX_PATH]; wsprintfW(search,L"%s\\*",g_currentPath);
    HANDLE h=FindFirstFileW(search,&fd); if(h==INVALID_HANDLE_VALUE) return;
    int idx=0; LVITEMW it={0}; it.mask=LVIF_TEXT; it.iItem=idx; it.pszText=(LPWSTR)L"[..]"; ListView_InsertItem(g_hListView,&it); idx++;
    do{
        if(!wcscmp(fd.cFileName,L".")) continue;
        if(!wcscmp(fd.cFileName,L"..")) continue;
        it.iItem=idx; it.pszText=fd.cFileName; ListView_InsertItem(g_hListView,&it);
        bool isDir=(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)!=0;
        if(isDir){ ListView_SetItemText(g_hListView,idx,1,(LPWSTR)L"<DIR>"); }
        else { wchar_t s[64]; wsprintfW(s,L"%lu KB",fd.nFileSizeLow/1024); ListView_SetItemText(g_hListView,idx,1,s); }
        idx++;
    }while(FindNextFileW(h,&fd)); FindClose(h);
}

void NavigateToTypedPath(){
    wchar_t typed[MAX_PATH]; GetWindowTextW(g_hEditPath,typed,MAX_PATH); PathRemoveBlanksW(typed);
    size_t tlen=wcslen(typed); if(tlen>3 && typed[tlen-1]==L'\\') typed[tlen-1]=0;
    if(!PathFileExistsW(typed)){ MessageBoxW(nullptr,typed,L"Folder not found",MB_OK); return; }
    wcscpy_s(g_currentPath,MAX_PATH,typed); SetWindowTextW(g_hEditPath,g_currentPath); RefreshFileList();
}

LRESULT CALLBACK EditSubclassProc(HWND hWnd,UINT msg,WPARAM wParam,LPARAM lParam){
    if(msg==WM_KEYDOWN && wParam==VK_RETURN){ NavigateToTypedPath(); return 0; }
    return CallWindowProcW(g_oldEditProc,hWnd,msg,wParam,lParam);
}

LRESULT CALLBACK WndProc(HWND hWnd,UINT msg,WPARAM wParam,LPARAM lParam){
 switch(msg){
  case WM_CREATE:{
   InitCommonControls();
   g_hListView=CreateWindowExW(0,WC_LISTVIEWW,L"",WS_VISIBLE|WS_CHILD|LVS_REPORT|LVS_SINGLESEL|WS_BORDER,10,10,760,370,hWnd,(HMENU)ID_LISTVIEW,GetModuleHandleW(nullptr),nullptr);
   ListView_SetExtendedListViewStyle(g_hListView,LVS_EX_FULLROWSELECT|LVS_EX_GRIDLINES);
   LVCOLUMNW col={0}; col.mask=LVCF_TEXT|LVCF_WIDTH; col.cx=600; col.pszText=(LPWSTR)L"Name"; ListView_InsertColumn(g_hListView,0,&col);
   col.cx=150; col.pszText=(LPWSTR)L"Size"; ListView_InsertColumn(g_hListView,1,&col);
   g_hEditPath=CreateWindowExW(WS_EX_CLIENTEDGE,L"EDIT",g_currentPath,WS_VISIBLE|WS_CHILD|ES_AUTOHSCROLL,10,395,450,28,hWnd,(HMENU)ID_EDIT_PATH,GetModuleHandleW(nullptr),nullptr);
   g_oldEditProc=(WNDPROC)SetWindowLongPtrW(g_hEditPath,GWLP_WNDPROC,(LONG_PTR)EditSubclassProc);
   CreateWindowW(L"BUTTON",L"Browse...",WS_VISIBLE|WS_CHILD,470,394,90,30,hWnd,(HMENU)ID_BTN_BROWSE,nullptr,nullptr);
   CreateWindowW(L"BUTTON",L"Extract",WS_VISIBLE|WS_CHILD|BS_DEFPUSHBUTTON,570,394,190,30,hWnd,(HMENU)ID_BTN_EXTRACT,nullptr,nullptr);
   g_hStatus=CreateWindowW(L"STATIC",L"Doorzip Extractor V4 - Chunked + Single File + Subfolders",WS_VISIBLE|WS_CHILD,10,435,760,20,hWnd,nullptr,nullptr,nullptr);
   RefreshFileList(); break;
  }
  case WM_COMMAND:{
   int id=LOWORD(wParam);
   if(id==ID_BTN_BROWSE){
    wchar_t picked[MAX_PATH] = L"";
    if(PickFolderModern(hWnd, L"Select folder", picked)){
        wcscpy_s(g_currentPath, MAX_PATH, picked);
        SetWindowTextW(g_hEditPath, g_currentPath);
        RefreshFileList();
    }
   }
   if(id==ID_BTN_EXTRACT){
    int sel=ListView_GetNextItem(g_hListView,-1,LVNI_SELECTED);
    if(sel<=0){ MessageBoxW(hWnd,L"Select an archive file first!",L"Doorzip Extractor",MB_OK); break; }
    wchar_t n[MAX_PATH]; ListView_GetItemText(g_hListView,sel,0,n,MAX_PATH);
    wchar_t fullPath[MAX_PATH]; wsprintfW(fullPath,L"%s\\%s",g_currentPath,n);
    wchar_t destDir[MAX_PATH] = L"";
    if(PickFolderModern(hWnd, L"Select Extraction Destination Folder", destDir)){
        if(ExtractArchive(fullPath, destDir)){
            MessageBoxW(hWnd,L"Extraction successful!",L"Doorzip Extractor",MB_OK);
        } else {
            MessageBoxW(hWnd,L"Extraction FAILED. Archive is invalid, corrupted, or uses an unsupported format.\n\nYour original archive was NOT deleted and NO fake .bin file was created.",L"Doorzip Extractor",MB_OK|MB_ICONERROR);
        }
    }
   }
   break;
  }
  case WM_NOTIFY:{
   LPNMHDR hdr=(LPNMHDR)lParam;
   if(hdr->idFrom==ID_LISTVIEW && hdr->code==NM_DBLCLK){
    int sel=ListView_GetNextItem(g_hListView,-1,LVNI_SELECTED);
    if(sel>=0){
     wchar_t n[MAX_PATH]; ListView_GetItemText(g_hListView,sel,0,n,MAX_PATH);
     if(!wcscmp(n,L"[..]")){
      PathRemoveFileSpecW(g_currentPath); if(!wcslen(g_currentPath)) wcscpy_s(g_currentPath,MAX_PATH,L"C:\\");
     } else {
      wchar_t np[MAX_PATH]; wsprintfW(np,L"%s\\%s",g_currentPath,n);
      if(PathIsDirectoryW(np)) wcscpy_s(g_currentPath,MAX_PATH,np);
     }
     SetWindowTextW(g_hEditPath,g_currentPath); RefreshFileList();
    }
   }
   break;
  }
  case WM_DESTROY: PostQuitMessage(0); break;
  default: return DefWindowProcW(hWnd,msg,wParam,lParam);
 } return 0;
}

int WINAPI wWinMain(HINSTANCE hI,HINSTANCE,LPWSTR,int nCmd){
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    WNDCLASSW wc={0}; wc.lpfnWndProc=WndProc; wc.hInstance=hI; wc.lpszClassName=L"DoorzipExtractorClass";
    wc.hbrBackground=(HBRUSH)(COLOR_WINDOW+1); wc.hCursor=LoadCursorW(nullptr,IDC_ARROW);
    RegisterClassW(&wc);
    HWND w=CreateWindowW(wc.lpszClassName,L"Doorzip Extractor V4 (Chunked + Single File)",WS_OVERLAPPEDWINDOW,0,0,800,500,nullptr,nullptr,hI,nullptr);
    ShowWindow(w,nCmd);
    MSG m; while(GetMessageW(&m,nullptr,0,0)){ TranslateMessage(&m); DispatchMessageW(&m); }
    CoUninitialize();
    return 0;
}