#pragma once
#include <windows.h>
#include <array>

inline bool clipboard_has_files() {
  if (IsClipboardFormatAvailable(CF_HDROP)) return true;
  static const std::array<UINT, 5> file_formats = {
    RegisterClipboardFormatW(L"Shell IDList Array"),
    RegisterClipboardFormatW(L"FileGroupDescriptorW"),
    RegisterClipboardFormatW(L"FileGroupDescriptor"),
    RegisterClipboardFormatW(L"FileNameW"),
    RegisterClipboardFormatW(L"FileName"),
  };
  for (UINT fmt : file_formats) {
    if (fmt && IsClipboardFormatAvailable(fmt)) return true;
  }
  return false;
}
