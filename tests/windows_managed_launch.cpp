#include "../apps/windows-host/managed_launch.hpp"
#include "../apps/windows-host/system_relay.hpp"
#include <iostream>
#include <cstdlib>
#define CHECK(x) do { if(!(x)){std::cerr<<"Failed line "<<__LINE__<<'\n';std::exit(1);} }while(0)
int main() {
  auto value=managed_launch(L"B:\\workspace\\folder with spaces\\host.conf","12345");
  CHECK(value && value->parent==12345 && value->directory==L"B:\\workspace\\folder with spaces");
  for(const auto& invalid:{"","0","-1","12a","4294967296","999999999999999"})CHECK(!managed_launch(L"B:\\workspace\\host.conf",invalid));
  CHECK(!managed_launch(L"host.conf","123"));
  CHECK(!managed_launch(L"B:\\workspace\\other.conf","123"));
  std::wstring parent;std::filesystem::path config;
  CHECK(parse_relay_request(relay_request(4321,L"B:\\a b\\host.conf"),parent,config) && parent==L"4321" && config==L"B:\\a b\\host.conf");
  // A quote would let the path break out of the SYSTEM host's command line.
  for(const auto& invalid:{L"",L"4321",L"\nB:\\host.conf",L"4321\nB:\\\" --x\\host.conf",L"\u0131\nB:\\host.conf",L"12a\nB:\\host.conf"})
    CHECK(!parse_relay_request(invalid,parent,config));
  std::cout<<"Managed host: parent validation, per-session paths and SYSTEM relay requests passed\n";
}
