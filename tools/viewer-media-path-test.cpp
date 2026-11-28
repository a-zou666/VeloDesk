#include "../apps/windows-rust/viewer-core/media_path.hpp"
#include <cassert>
#include <iostream>
int main() {
  using A=ViewerMediaPath::Action;
  ViewerMediaPath p;
  assert(p.sample(1000,30)==A::none);
  assert(p.sample(2000,30)==A::none);
  assert(p.sample(3000,29.9)==A::none);
  assert(p.sample(4000,30)==A::none);
  assert(p.sample(5000,31)==A::none);
  assert(p.sample(6000,30)==A::tcp);
  p.switched(6000,"tcp");
  assert(p.sample(125999,0)==A::none);
  assert(p.sample(126000,0)==A::udp);
  p.failed(126000,"udp");
  assert(p.sample(245999,0)==A::none);
  assert(p.sample(246000,0)==A::udp);
  p.switched(246000,"udp");p.switched(250000,"tcp");
  assert(p.backoff==1 && p.retry_at==550000);
  p.switched(550000,"udp");p.switched(551000,"tcp");assert(p.backoff==2);
  p.switched(1451000,"udp");p.switched(1452000,"tcp");assert(p.backoff==3);
  p.switched(3252000,"udp");p.switched(3852000,"tcp");assert(p.backoff==0);
  ViewerMediaPath q;q.failed(1000,"tcp");assert(q.sample(10999,100)==A::none);
  assert(q.sample(11000,100)==A::none);assert(q.sample(12000,100)==A::none);assert(q.sample(13000,100)==A::tcp);
  std::cout << "PASS Android MediaPath thresholds, interrupted loss, retry waits, failure, stable reset\n";
}
