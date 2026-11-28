#pragma once
// Every host log line (stdout and stderr share one file) starts with local wall-clock time, so a
// report such as "it hung for a while" can be matched to what the host was doing.
#include <windows.h>
#include <cstdio>
#include <iostream>
#include <mutex>
#include <streambuf>
#include <string>

inline std::string log_stamp() {
  SYSTEMTIME t;GetLocalTime(&t);char text[20];
  snprintf(text,sizeof(text),"%02d:%02d:%02d.%03d ",t.wHour,t.wMinute,t.wSecond,t.wMilliseconds);return text;
}
// Collects fragments until a newline, then writes the whole stamped line at once.
class StampedBuffer : public std::streambuf {
 public:
  explicit StampedBuffer(std::streambuf* target):target_(target){}
 protected:
  int_type overflow(int_type c)override{
    if(traits_type::eq_int_type(c,traits_type::eof()))return traits_type::not_eof(c);
    char ch=traits_type::to_char_type(c);add(&ch,1);return c;
  }
  std::streamsize xsputn(const char* data,std::streamsize size)override{add(data,size_t(size));return size;}
  int sync()override{return 0;}
 private:
  void add(const char* data,size_t size){
    static std::mutex write_mutex;std::lock_guard lock(write_mutex);
    for(size_t i=0;i<size;++i){
      pending_.push_back(data[i]);
      if(data[i]=='\n'||pending_.size()>=4096){
        if(data[i]!='\n')pending_.push_back('\n');
        const auto line=log_stamp()+pending_;target_->sputn(line.data(),std::streamsize(line.size()));target_->pubsync();pending_.clear();
      }
    }
  }
  std::streambuf* target_;std::string pending_;
};
// Intentionally leaked: late output from static destructors must still find a live buffer.
inline void stamp_log_lines(){
  std::cout.rdbuf(new StampedBuffer(std::cout.rdbuf()));
  std::cerr.rdbuf(new StampedBuffer(std::cerr.rdbuf()));
}
