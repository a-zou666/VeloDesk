#pragma once
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <shlobj.h>
#include <wincrypt.h>
#include <winhttp.h>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>
#include "managed_launch.hpp"
#include "../windows-rust/viewer-core/json.hpp"

namespace supervisor {
namespace fs=std::filesystem;
using rpv_json::Value;
using rpv_json::quote;
using std::string;
using std::wstring;
using Path=fs::path;
constexpr DWORD max_message=16384;

[[noreturn]] inline void fail(const char* operation,DWORD error=GetLastError()){
  throw std::system_error(int(error),std::system_category(),operation);
}
inline void check(BOOL ok,const char* operation){if(!ok)fail(operation);}
inline void require(bool ok){if(!ok)throw std::invalid_argument("Invalid enrollment or request");}

struct Handle {
  HANDLE h=nullptr;
  Handle()=default;
  explicit Handle(HANDLE value):h(value==INVALID_HANDLE_VALUE?nullptr:value){}
  ~Handle(){reset();}
  Handle(const Handle&)=delete;
  Handle(Handle&& other) noexcept:h(std::exchange(other.h,nullptr)){}
  Handle& operator=(Handle&& other) noexcept {
    reset();h=std::exchange(other.h,nullptr);return *this;
  }
  void reset(){if(h)CloseHandle(std::exchange(h,nullptr));}
  explicit operator bool() const{return h!=nullptr;}
};
using Local=std::unique_ptr<void,decltype(&LocalFree)>;
inline Local descriptor(const wstring& sddl){
  PSECURITY_DESCRIPTOR value=nullptr;
  check(ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(),SDDL_REVISION_1,&value,nullptr),"security descriptor");
  return Local(value,LocalFree);
}
inline string sid_text(PSID sid){
  char* text=nullptr;
  check(ConvertSidToStringSidA(sid,&text),"format SID");
  Local release(text,LocalFree);
  return text;
}
inline string user_sid(HANDLE token){
  alignas(TOKEN_USER) BYTE data[sizeof(TOKEN_USER)+SECURITY_MAX_SID_SIZE];
  DWORD size=0;
  check(GetTokenInformation(token,TokenUser,data,sizeof(data),&size),"query SID");
  return sid_text(reinterpret_cast<TOKEN_USER*>(data)->User.Sid);
}
inline string canonical_sid(const string& value){
  PSID sid=nullptr;
  require(ConvertStringSidToSidA(value.c_str(),&sid)!=FALSE);
  Local release(sid,LocalFree);
  require(sid_text(sid)==value);
  return value;
}
inline Path known_folder(REFKNOWNFOLDERID id){
  wchar_t* name=nullptr;
  HRESULT result=SHGetKnownFolderPath(id,KF_FLAG_DEFAULT,nullptr,&name);
  if(FAILED(result))fail("known folder",HRESULT_CODE(result));
  std::unique_ptr<wchar_t,decltype(&CoTaskMemFree)> release(name,CoTaskMemFree);
  return Path(name);
}
inline Path image_path(HANDLE process,DWORD flags=0){
  wstring name(32768,0);DWORD size=DWORD(name.size());
  check(QueryFullProcessImageNameW(process,flags,name.data(),&size),"process image");
  name.resize(size);
  return Path(name);
}
inline bool same_path(const Path& a,const Path& b){
  return CompareStringOrdinal(a.c_str(),-1,b.c_str(),-1,TRUE)==CSTR_EQUAL;
}

// Check the actual object, including its owner. Never adopt or recursively
// "repair" a user-created ProgramData tree, junction, or writable install.
inline bool trusted_sid(PSID sid){
  return IsWellKnownSid(sid,WinLocalSystemSid) || IsWellKnownSid(sid,WinBuiltinAdministratorsSid) ||
    sid_text(sid)=="S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464"; // TrustedInstaller
}
inline void verify_object(HANDLE object,bool directory,bool private_data){
  BY_HANDLE_FILE_INFORMATION info{};
  check(GetFileInformationByHandle(object,&info),"file metadata");
  if((info.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT) ||
     bool(info.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)!=directory || (!directory && info.nNumberOfLinks!=1))
    fail("unsafe file type",ERROR_ACCESS_DENIED);
  PACL acl=nullptr;PSID owner=nullptr;PSECURITY_DESCRIPTOR sd=nullptr;
  DWORD result=GetSecurityInfo(object,SE_FILE_OBJECT,OWNER_SECURITY_INFORMATION|DACL_SECURITY_INFORMATION,
                               &owner,nullptr,&acl,nullptr,&sd);
  if(result!=ERROR_SUCCESS)fail("file ACL",result);
  Local release(sd,LocalFree);
  if(!owner || !trusted_sid(owner) || !acl)fail("untrusted file owner or DACL",ERROR_ACCESS_DENIED);
  for(DWORD i=0;i<acl->AceCount;++i){
    void* raw=nullptr;
    check(GetAce(acl,i,&raw),"read ACE");
    auto ace=static_cast<ACCESS_ALLOWED_ACE*>(raw);
    if(ace->Header.AceType==ACCESS_DENIED_ACE_TYPE)continue;
    if(ace->Header.AceType!=ACCESS_ALLOWED_ACE_TYPE)fail("unsupported file ACE",ERROR_ACCESS_DENIED);
    if(!private_data && (ace->Header.AceFlags&INHERIT_ONLY_ACE))continue;
    constexpr DWORD modify=GENERIC_ALL|GENERIC_WRITE|WRITE_DAC|WRITE_OWNER|DELETE|FILE_DELETE_CHILD|
      FILE_WRITE_ATTRIBUTES|FILE_WRITE_EA|FILE_WRITE_DATA|FILE_APPEND_DATA;
    if((private_data || (ace->Mask&modify)) && !trusted_sid(&ace->SidStart))
      fail("untrusted file access",ERROR_ACCESS_DENIED);
  }
}
inline Handle verify_path(const Path& path,bool directory,bool private_data){
  Handle file(CreateFileW(path.c_str(),READ_CONTROL|FILE_READ_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                          nullptr,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OPEN_REPARSE_POINT,nullptr));
  if(!file)fail("open trusted path");
  verify_object(file.h,directory,private_data);
  return file;
}
inline Path installed_directory(bool requireChildren=true){
  auto dir=known_folder(FOLDERID_ProgramFiles)/L"RDPPlus";
  if(!same_path(image_path(GetCurrentProcess()),dir/L"rdpplus-service.exe"))
    fail("service outside installation",ERROR_ACCESS_DENIED);
  verify_path(dir,true,false);
  verify_path(dir/L"rdpplus-service.exe",false,false);
  if(requireChildren)
    for(auto name:{L"rdpplus-host.exe",L"rdpplus-signal.exe",L"RDPPlus.exe"})verify_path(dir/name,false,false);
  return dir;
}
inline bool present(const Path& file){
  DWORD attr=GetFileAttributesW(file.c_str());
  if(attr!=INVALID_FILE_ATTRIBUTES)return true;
  DWORD error=GetLastError();
  if(error==ERROR_FILE_NOT_FOUND || error==ERROR_PATH_NOT_FOUND)return false;
  fail("stat state",error);
}
inline void erase_file(const Path& path){
  if(!DeleteFileW(path.c_str()) && GetLastError()!=ERROR_FILE_NOT_FOUND)fail("delete state");
}
inline void private_folder(const Path& path){
  auto sd=descriptor(L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)");
  SECURITY_ATTRIBUTES sa{sizeof(sa),sd.get(),FALSE};
  if(!CreateDirectoryW(path.c_str(),&sa) && GetLastError()!=ERROR_ALREADY_EXISTS)fail("create state directory");
  verify_path(path,true,true);
}
inline void atomic_write(const Path& path,const string& data){
  const auto temp=Path(path.wstring()+L".tmp");
  erase_file(temp);
  Handle output(CreateFileW(temp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr));
  if(!output)fail("create state temp");
  DWORD bytes=0;
  check(WriteFile(output.h,data.data(),DWORD(data.size()),&bytes,nullptr),"write state");
  if(bytes!=data.size())fail("short state write",ERROR_WRITE_FAULT);
  check(FlushFileBuffers(output.h),"flush state");
  output.reset();
  check(MoveFileExW(temp.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH),"commit state");
}
inline string read_state(const Path& path){
  Handle file(CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_DELETE,nullptr,
                          OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr));
  if(!file)fail("open state");
  verify_object(file.h,false,true);
  string data(max_message+1,'\0');
  DWORD n=0;
  check(ReadFile(file.h,data.data(),DWORD(data.size()),&n,nullptr),"read state");
  require(n<=max_message);
  data.resize(n);
  return data;
}

inline string base64(const DATA_BLOB& output){
  DWORD size=0;
  constexpr DWORD format=CRYPT_STRING_BASE64|CRYPT_STRING_NOCRLF;
  check(CryptBinaryToStringA(output.pbData,output.cbData,format,nullptr,&size),"base64 size");
  string result(size,0);
  check(CryptBinaryToStringA(output.pbData,output.cbData,format,result.data(),&size),"base64 credential");
  result.resize(size);
  return result;
}
// User-scope DPAPI while running as LocalSystem. Never use machine scope,
// even for an administrator-readable backup of the protected JSON.
inline string protect(const string& secret){
  require(local_secret(secret));
  DATA_BLOB input{DWORD(secret.size()),reinterpret_cast<BYTE*>(const_cast<char*>(secret.data()))},output{};
  check(CryptProtectData(&input,L"VeloDesk",nullptr,nullptr,nullptr,CRYPTPROTECT_UI_FORBIDDEN,&output),"protect credential");
  Local release(output.pbData,LocalFree);
  return base64(output);
}
inline void verify_protected(const string& encoded){
  require(!encoded.empty() && encoded.size()<=4096);
  std::vector<BYTE> bytes(encoded.size());
  DWORD size=DWORD(bytes.size());
  require(CryptStringToBinaryA(encoded.data(),size,CRYPT_STRING_BASE64,bytes.data(),&size,nullptr,nullptr)!=FALSE);
  DATA_BLOB input{size,bytes.data()},clear{};
  // CryptStringToBinary also accepts whitespace and noncanonical padding.
  // The Go reader uses StdEncoding.Strict and rejects CR/LF.
  require(size && base64(input)==encoded);
  if(!CryptUnprotectData(&input,nullptr,nullptr,nullptr,nullptr,CRYPTPROTECT_UI_FORBIDDEN,&clear))
    throw std::invalid_argument("Undecryptable enrollment (DPAPI "+std::to_string(GetLastError())+")");
  Local release(clear.pbData,LocalFree);
  const bool valid=clear.cbData==43 && local_secret({reinterpret_cast<char*>(clear.pbData),clear.cbData});
  SecureZeroMemory(clear.pbData,clear.cbData);
  require(valid);
}

inline unsigned integer(const Value& field,unsigned upper=0x7fffffffU){
  require(field.kind==Value::number && field.numeric>=0 && field.numeric<=upper &&
          std::trunc(field.numeric)==field.numeric);
  return static_cast<unsigned>(field.numeric);
}
inline void check_server(const string& server,const string& pin){
  require(pin.size()==64 && pin.find_first_not_of("0123456789abcdefABCDEF")==string::npos);
  require(server.starts_with("https://") && server.size()<=512 && server.find_first_not_of(
      "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.:/-[]")==string::npos);
  wstring wide(server.begin(),server.end());
  URL_COMPONENTS url{sizeof(url)};
  url.dwHostNameLength=url.dwUrlPathLength=DWORD(-1);
  require(WinHttpCrackUrl(wide.c_str(),DWORD(wide.size()),0,&url) && url.nScheme==INTERNET_SCHEME_HTTPS &&
          url.dwHostNameLength && url.nPort && (!url.dwUrlPathLength ||
          (url.dwUrlPathLength==1 && url.lpszUrlPath[0]==L'/')));
}

// The uninstalling owner can read the binding, but only the SYSTEM agent
// can unprotect the two enrollment secrets.
struct EnrollmentTarget {
  string device,ownerSid,server,pin;
  unsigned revision=0;
  void read_target(const Value& obj,const string& caller={}){
    ownerSid=canonical_sid(obj.has("ownerSid")?obj.at("ownerSid").str():caller);
    device=obj.at("device").str();
    require(device.size()==9 && device.find_first_not_of("0123456789")==string::npos);
    revision=integer(obj.at("revision")); // Newly bound devices start at revision zero.
    server=obj.at("server").str();
    pin=obj.at("pin").str();
    check_server(server,pin);
  }
};
struct Enrollment : EnrollmentTarget {
  bool enabled=false;
  string hostCredential,deviceBoxKey;
  static Enrollment decode(const Value& obj,bool from_disk,const string& caller={}){
    Enrollment result;
    if(from_disk){
      require(obj.members.size()==9 && integer(obj.at("version"))==2);
      result.enabled=obj.at("enabled").boolean_value();
    }else{
      require(obj.members.size()==(obj.has("ownerSid")?8u:7u));
      result.enabled=true;
    }
    result.read_target(obj,caller);
    auto credential=[&](const char* name){
      const auto& field=obj.at(name);
      require(field.kind==Value::string);
      if(from_disk){verify_protected(field.text);return field.text;}
      return protect(field.text);
    };
    result.hostCredential=credential("hostCredential");
    result.deviceBoxKey=credential("deviceBoxKey");
    return result;
  }
  string endpoint() const{return "\"server\":"+quote(server)+",\"pin\":"+quote(pin);}
  string metadata() const{
    return string("\"enabled\":")+(enabled?"true":"false")+",\"device\":"+quote(device)+
      ",\"revision\":"+std::to_string(revision)+",\"ownerSid\":"+quote(ownerSid);
  }
  string encode() const{
    return "{\"version\":2,"+metadata()+",\"hostCredential\":"+quote(hostCredential)+
           ",\"deviceBoxKey\":"+quote(deviceBoxKey)+","+endpoint()+"}";
  }
};

struct State {
  const Path product=known_folder(FOLDERID_ProgramData)/L"VeloDesk";
  const Path root=product/L"Host",session=root/L"session";
  const Path enrollment=root/L"enrollment.dat",server=root/L"server.json";
  const Path quarantine=root/L"enrollment.dat.corrupt";
  const Path upgrade=root/L"upgrade.dat";
  const Path config=session/L"host.conf",status=session/L"host-status.txt";
  const Path stop=session/L"stop",agentStop=session/L"agent.stop",revoked=session/L"revoked";
  std::optional<Enrollment> record;
  bool recovery=false;
  bool enabled() const{return record && record->enabled;}
  void prepare(){
    private_folder(product);
    private_folder(root);
    private_folder(session);
  }
  void clear_session(){
    for(const auto& file:{config,status,stop,agentStop,session/L"pairing.txt",session/L"sharing.json"}){
      erase_file(file);
      erase_file(file.wstring()+L".tmp");
    }
  }
  void clear_authorization(){
    erase_file(enrollment);
    record.reset();
    erase_file(server);
    erase_file(enrollment.wstring()+L".tmp");
    erase_file(server.wstring()+L".tmp");
    clear_session();
    erase_file(revoked); // Keep the revocation marker until deletion commits.
  }
  void clear_upgrade() const{
    if(!present(root))return;
    verify_path(product,true,true);
    verify_path(root,true,true);
    erase_file(upgrade);
    erase_file(upgrade.wstring()+L".tmp");
  }
  // Uninstall only. Normal recovery must retain the marker across restarts.
  void remove_quarantines(){
    const auto prefix=quarantine.filename().wstring()+L".";
    for(const auto& entry:fs::directory_iterator(root)){
      const auto name=entry.path().filename().wstring();
      if(name.compare(0,prefix.size(),prefix)==0 && name.size()>prefix.size() &&
         name.find_first_not_of(L"0123456789",prefix.size())==wstring::npos)
        erase_file(entry.path());
    }
    erase_file(quarantine);
    recovery=false;
  }
  void archive_quarantine(){
    if(!present(quarantine))return;
    const auto archive=quarantine.wstring()+L"."+std::to_wstring(GetTickCount64());
    check(MoveFileExW(quarantine.c_str(),archive.c_str(),MOVEFILE_WRITE_THROUGH),"archive previous damaged enrollment");
  }
  void quarantine_enrollment(){
    archive_quarantine();
    check(MoveFileExW(enrollment.c_str(),quarantine.c_str(),MOVEFILE_WRITE_THROUGH),"quarantine damaged enrollment");
    recovery=true;
    clear_authorization();
  }
  void load(){
    prepare();
    if(present(revoked) || !present(enrollment)){
      recovery=present(quarantine);
      clear_authorization();
      return;
    }
    try{
      record=Enrollment::decode(rpv_json::parse(read_state(enrollment)),true);
    }catch(const std::system_error&){
      throw; // ACL, I/O and system failures are not malformed enrollment data.
    }catch(const std::invalid_argument&){
      quarantine_enrollment();return;
    }catch(const std::runtime_error&){
      quarantine_enrollment();return; // JSON syntax, missing field or wrong type
    }
    archive_quarantine();
    recovery=false;
    // enrollment.dat is authoritative even across a crash between renames.
    atomic_write(server,"{"+record->endpoint()+"}");
    clear_session();
  }
  void save(Enrollment next){
    atomic_write(enrollment,next.encode());
    record=std::move(next);
    atomic_write(server,"{"+record->endpoint()+"}");
    archive_quarantine();
    recovery=false;
  }
};
} // namespace supervisor
