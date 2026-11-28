#pragma once
#include <windows.h>
#include <cwchar>

// UAC prompts and the lock screen run on the Winlogon desktop. Only a SYSTEM
// process can open it; such a process must move each capture or input thread
// to the desktop currently receiving input. Elsewhere this is a cheap no-op.
inline bool follow_input_desktop() {
  thread_local HDESK attached=nullptr;
  HDESK input=OpenInputDesktop(0,FALSE,GENERIC_ALL);
  if(!input)return false;
  wchar_t current[64]{},wanted[64]{};DWORD bytes=0;
  GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()),UOI_NAME,current,sizeof(current)-sizeof(wchar_t),&bytes);
  GetUserObjectInformationW(input,UOI_NAME,wanted,sizeof(wanted)-sizeof(wchar_t),&bytes);
  if(wcscmp(current,wanted)==0){CloseDesktop(input);return true;}
  if(!SetThreadDesktop(input)){CloseDesktop(input);return false;}
  if(attached)CloseDesktop(attached);
  attached=input;return true;
}

inline bool running_as_system() {
  HANDLE token=nullptr;if(!OpenProcessToken(GetCurrentProcess(),TOKEN_QUERY,&token))return false;
  alignas(TOKEN_USER) unsigned char buffer[128];DWORD bytes=0;bool system=false;
  if(GetTokenInformation(token,TokenUser,buffer,sizeof(buffer),&bytes))
    system=IsWellKnownSid(reinterpret_cast<TOKEN_USER*>(buffer)->User.Sid,WinLocalSystemSid);
  CloseHandle(token);return system;
}
