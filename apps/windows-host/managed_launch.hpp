#pragma once
#include <windows.h>
#include <wtsapi32.h>
#include <winternl.h>
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#include <charconv>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#pragma comment(lib,"ntdll.lib")

// Same byte alphabet and length as the signal agent's validRoomID.
inline bool local_secret(std::string_view token) {
  return token.size()==43 && token.find_first_not_of(
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_")==std::string_view::npos;
}

inline bool managed_console_policy(){
  return GetEnvironmentVariableW(L"RDPPLUS_MANAGED_CONSOLE",nullptr,0)!=0;
}

namespace managed_io {
using File=std::unique_ptr<void,decltype(&CloseHandle)>;
[[noreturn]] inline void reject(DWORD code=GetLastError()){
  throw std::system_error(int(code),std::system_category(),"managed session file");
}

// Resolve relative to the drive root in a single kernel open. OPEN_REPARSE_POINT
// alone protects only the leaf. OBJ_DONT_REPARSE also rejects ancestor junctions
// during that open, without a check-then-reopen race in a user-owned directory.
inline File open(const std::filesystem::path& path,ACCESS_MASK access,ULONG disposition,ULONG sharing){
  const auto root=path.root_path().wstring();
  auto name=path.relative_path().wstring();
  if(root.size()!=3 || root[1]!=L':' || !path.is_absolute() || name.empty() ||
     name.size()>32766 || name.find_first_of(L":\0",0,2)!=std::wstring::npos ||
     path.lexically_normal()!=path || GetDriveTypeW(root.c_str())!=DRIVE_FIXED)
    reject(ERROR_INVALID_NAME);
  HANDLE drive=CreateFileW(root.c_str(),FILE_TRAVERSE,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                           nullptr,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
  if(drive==INVALID_HANDLE_VALUE)reject();
  File anchor(drive,CloseHandle);
  const auto bytes=USHORT(name.size()*sizeof(wchar_t));
  UNICODE_STRING relative{bytes,bytes,name.data()};
  OBJECT_ATTRIBUTES attributes{};
  InitializeObjectAttributes(&attributes,&relative,OBJ_CASE_INSENSITIVE|OBJ_DONT_REPARSE,drive,nullptr);
  IO_STATUS_BLOCK io{};
  HANDLE handle=nullptr;
  const auto result=NtCreateFile(&handle,access|FILE_READ_ATTRIBUTES|SYNCHRONIZE,&attributes,&io,
      nullptr,FILE_ATTRIBUTE_NORMAL,sharing,disposition,
      FILE_NON_DIRECTORY_FILE|FILE_OPEN_REPARSE_POINT|FILE_SYNCHRONOUS_IO_NONALERT,nullptr,0);
  if(result<0)reject(RtlNtStatusToDosError(result));
  File file(handle,CloseHandle);
  BY_HANDLE_FILE_INFORMATION info{};
  if(!GetFileInformationByHandle(handle,&info))reject();
  if((info.dwFileAttributes&(FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY)) ||
     info.nNumberOfLinks!=1 || GetFileType(handle)!=FILE_TYPE_DISK)reject(ERROR_ACCESS_DENIED);
  return file;
}

inline void write_status(const std::filesystem::path& path,const std::string& value){
  if(path.filename()!=L"host-status.txt")reject(ERROR_INVALID_NAME);
  auto file=open(path,GENERIC_WRITE,FILE_OPEN_IF,FILE_SHARE_READ);
  // FILE_OPEN_IF does not truncate. Only modify the verified handle.
  const auto line=value+"\n";
  DWORD written=0;
  if(!WriteFile(file.get(),line.data(),DWORD(line.size()),&written,nullptr))reject();
  if(written!=line.size())reject(ERROR_WRITE_FAULT);
  if(!SetEndOfFile(file.get()))reject();
}

// For the managed host's stdout/stderr redirection. Convert the checked
// handle directly to a CRT stream, without reopening its pathname.
inline FILE* open_log(const std::filesystem::path& directory){
  try{
    auto file=open(directory/L"rdpplus-host.exe.log",FILE_APPEND_DATA,FILE_OPEN_IF,FILE_SHARE_READ|FILE_SHARE_WRITE);
    int fd=_open_osfhandle(reinterpret_cast<intptr_t>(file.get()),_O_WRONLY|_O_APPEND|_O_TEXT);
    if(fd<0)return nullptr;
    file.release();
    FILE* stream=_fdopen(fd,"a");
    if(!stream)_close(fd);
    return stream;
  }catch(const std::system_error& e){
    std::fprintf(stderr,"Managed log rejected: %s\n",e.what());
    return nullptr;
  }
}
} // namespace managed_io

// Session zero is reserved for services. WTS returns -1 during console handoff.
inline constexpr bool valid_console_id(unsigned long id){
  return id!=0 && id!=0xffffffffUL;
}

// During a handoff Windows briefly reports no attached console. Never cache
// the old ID as authorization for a launch or a connection.
inline DWORD stable_console_session(){
  DWORD id=WTSGetActiveConsoleSessionId();
  for(int i=0;id==MAXDWORD && i<15;++i){
    Sleep(50);
    id=WTSGetActiveConsoleSessionId();
  }
  return id;
}

template<class T>
inline std::optional<T> session_field(DWORD id,WTS_INFO_CLASS field){
  LPWSTR data=nullptr;
  DWORD size=0;
  if(!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE,id,field,&data,&size))return {};
  std::unique_ptr<void,decltype(&WTSFreeMemory)> release(data,WTSFreeMemory);
  if(!data || size<sizeof(T))return {};
  return *reinterpret_cast<const T*>(data);
}

inline bool rdp_session(DWORD id){
  if(session_field<USHORT>(id,WTSClientProtocolType)==2)return true;
  // A disconnected RDP station can outlive its client protocol information.
  LPWSTR name=nullptr;
  DWORD size=0;
  if(!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE,id,WTSWinStationName,&name,&size))return false;
  std::unique_ptr<void,decltype(&WTSFreeMemory)> release(name,WTSFreeMemory);
  return name && size>=4*sizeof(wchar_t) && _wcsnicmp(name,L"RDP-",4)==0;
}

struct ManagedLaunch {
  std::filesystem::path directory;
  unsigned long parent;
};
// Local CLI validation only. A managed command line is never an IPC capability.
inline std::optional<ManagedLaunch> managed_launch(const std::filesystem::path& config, const std::string& parent) {
  if(config.filename()!=L"host.conf" || !config.is_absolute() || parent.empty() || parent.size()>10 ||
     config.native().find_first_of(L"\"\n\r\0",0,4)!=std::wstring::npos)return {};
  unsigned long pid=0;
  const auto end=parent.data()+parent.size();
  const auto result=std::from_chars(parent.data(),end,pid);
  if(result.ec!=std::errc{} || result.ptr!=end || !pid)return {};
  return ManagedLaunch{config.parent_path(),pid};
}
