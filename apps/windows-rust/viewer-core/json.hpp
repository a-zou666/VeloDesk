#pragma once
#include <map>
#include <string>
#include <vector>
#include <stdexcept>
#include <charconv>
namespace rpv_json {
struct Value {
 enum Kind {null,boolean,number,string,array,object} kind=null;
 bool flag=false;double numeric=0;std::string text;std::vector<Value> items;std::map<std::string,Value> members;
 const Value& at(const std::string& key)const{if(kind!=object||!members.contains(key))throw std::runtime_error("Missing JSON field: "+key);return members.at(key);}
 bool has(const std::string& key)const{return kind==object&&members.contains(key);}
 bool is_bool()const{return kind==boolean;}
 std::string str()const{if(kind!=string)throw std::runtime_error("Expected JSON string");return text;}
 bool boolean_value()const{if(kind!=boolean)throw std::runtime_error("Expected JSON boolean");return flag;}
 int integer()const{if(kind!=number||numeric!=int(numeric))throw std::runtime_error("Expected JSON integer");return int(numeric);}
};
inline void utf8(std::string& s,unsigned v){if(v<=0x7f)s+=char(v);else if(v<=0x7ff){s+=char(0xc0|(v>>6));s+=char(0x80|(v&63));}else if(v<=0xffff){s+=char(0xe0|(v>>12));s+=char(0x80|((v>>6)&63));s+=char(0x80|(v&63));}else{s+=char(0xf0|(v>>18));s+=char(0x80|((v>>12)&63));s+=char(0x80|((v>>6)&63));s+=char(0x80|(v&63));}}
class Parser {
 const std::string& s;size_t pos=0;
 char take(){if(pos==s.size())throw std::runtime_error("Truncated JSON");return s[pos++];}
 void space(){while(pos<s.size()&&(s[pos]==' '||s[pos]=='\r'||s[pos]=='\n'||s[pos]=='\t'))pos++;}
 unsigned hex(){unsigned v=0;for(int i=0;i<4;i++){char c=take();unsigned n=c>='0'&&c<='9'?c-'0':c>='a'&&c<='f'?c-'a'+10:c>='A'&&c<='F'?c-'A'+10:16;if(n==16)throw std::runtime_error("Invalid JSON escape");v=v*16+n;}return v;}
 std::string string_value(){if(take()!='"')throw std::runtime_error("Expected JSON quote");std::string out;for(;;){unsigned char c=take();if(c=='"')return out;if(c<32)throw std::runtime_error("Control byte in JSON string");if(c!='\\'){out+=char(c);continue;}switch(take()){case '"':out+='"';break;case '\\':out+='\\';break;case '/':out+='/';break;case 'b':out+='\b';break;case 'f':out+='\f';break;case 'n':out+='\n';break;case 'r':out+='\r';break;case 't':out+='\t';break;case 'u':{unsigned n=hex();if(n>=0xd800&&n<=0xdbff){if(take()!='\\'||take()!='u')throw std::runtime_error("Missing JSON low surrogate");unsigned l=hex();if(l<0xdc00||l>0xdfff)throw std::runtime_error("Invalid JSON low surrogate");n=0x10000+((n-0xd800)<<10)+l-0xdc00;}else if(n>=0xdc00&&n<=0xdfff)throw std::runtime_error("Unexpected JSON low surrogate");utf8(out,n);break;}default:throw std::runtime_error("Unknown JSON escape");}}}
 Value value(int depth){if(depth>24)throw std::runtime_error("JSON nesting exceeds limit");space();if(pos==s.size())throw std::runtime_error("Empty JSON");Value v;char c=s[pos];
 if(c=='"'){v.kind=Value::string;v.text=string_value();return v;}
 if(c=='{'||c=='['){pos++;v.kind=c=='{'?Value::object:Value::array;space();if(pos<s.size()&&s[pos]==(c=='{'?'}':']')){pos++;return v;}for(;;){space();if(c=='{'){auto key=string_value();space();if(take()!=':')throw std::runtime_error("Expected JSON colon");if(v.members.contains(key))throw std::runtime_error("Duplicate JSON key");v.members.emplace(key,value(depth+1));}else v.items.push_back(value(depth+1));space();char end=take();if(end==(c=='{'?'}':']'))return v;if(end!=',')throw std::runtime_error("Expected JSON comma");}}
 if(s.compare(pos,4,"null")==0){pos+=4;return v;}if(s.compare(pos,4,"true")==0){pos+=4;v.kind=Value::boolean;v.flag=true;return v;}if(s.compare(pos,5,"false")==0){pos+=5;v.kind=Value::boolean;return v;}
 size_t start=pos;while(pos<s.size()&&(s[pos]=='-'||s[pos]=='+'||s[pos]=='.'||s[pos]=='e'||s[pos]=='E'||(s[pos]>='0'&&s[pos]<='9')))pos++;
 if(start==pos)throw std::runtime_error("Invalid JSON token");auto result=std::from_chars(s.data()+start,s.data()+pos,v.numeric);if(result.ec!=std::errc{}||result.ptr!=s.data()+pos)throw std::runtime_error("Invalid JSON number");v.kind=Value::number;return v;
 }
 public:explicit Parser(const std::string& input):s(input){}Value parse(){auto v=value(0);space();if(pos!=s.size())throw std::runtime_error("Trailing JSON data");return v;}
};
inline Value parse(const std::string& s){if(s.size()>4*1024*1024)throw std::runtime_error("JSON exceeds 4 MiB");return Parser(s).parse();}
inline std::string quote(const std::string& value){std::string out="\"";const char* hex="0123456789abcdef";for(unsigned char c:value){if(c=='"'||c=='\\'){out+='\\';out+=char(c);}else if(c<32){out+="\\u00";out+=hex[c>>4];out+=hex[c&15];}else out+=char(c);}return out+'"';}
}
