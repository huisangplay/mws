// Items 8/9/10/12: async client, server knobs, socket tuning, static precompressed + multi-mount
#include "mws.hpp"
#include "mws_client.hpp"
#include "mws_ws_client.hpp"
#include "mws_stream.hpp"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
using namespace mws;
static int g_pass=0,g_fail=0;
static void check(bool c,const char* n,const std::string& e=""){ if(c){++g_pass;std::printf("  [PASS] %s\n",n);}else{++g_fail;std::printf("  [FAIL] %s %s\n",n,e.c_str());} std::fflush(stdout); }
int main(){
 auto tmp=std::filesystem::temp_directory_path()/"mws_async_test";
 std::filesystem::create_directories(tmp/"a"); std::filesystem::create_directories(tmp/"b");
 { std::ofstream f(tmp/"a"/"hello.txt"); f<<"AAA"; }
 { std::ofstream f(tmp/"a"/"hello.txt.gz"); f<<"GZIPPED"; }
 { std::ofstream f(tmp/"a"/"hello.txt.br"); f<<"BROTLIED"; }
 { std::ofstream f(tmp/"b"/"hello.txt"); f<<"BBB"; }

 Server srv;
 srv.max_connections(100).header_timeout(std::chrono::seconds(5)).body_timeout(std::chrono::seconds(5))
    .body_min_rate(0).keep_alive_requests(100).drain_timeout(std::chrono::milliseconds(2000));
 srv.get("/hello",[](const Req&,Res& r){ r.text("hi"); });
 srv.post("/echo",[](const Req& q,Res& r){ r.text(q.body()); });
 srv.stream_post("/upload",[](const Req& q,Res& r){ q.body_stream([](std::string_view,bool){return true;}); q.on_stream_end([](const Req&,Res& rr){ rr.text("up"); }); });
 staticfiles::StaticFiles fa{ (tmp/"a").string() };
 staticfiles::StaticFiles fb{ (tmp/"b").string() };
 fa.serve(srv,"/static-a");
 fb.serve(srv,"/static-b");
 std::thread th([&]{ srv.run("127.0.0.1",18231); });
 std::this_thread::sleep_for(std::chrono::milliseconds(500));

 Client cli("http://127.0.0.1:18231");
 cli.timeout(std::chrono::seconds(5)).tcp_nodelay(true).socket_buffer_size(65536);
 std::atomic<int> sock_calls{0};
 cli.socket_option([&](LIBUS_SOCKET_DESCRIPTOR){ ++sock_calls; });

 // 8: future async
 { auto fut=cli.get_async("/hello"); auto r=fut.get(); check(r&&r->status==200&&r->body=="hi","item8 get_async"); }
 { auto fut=cli.post_async("/echo","abc","text/plain"); auto r=fut.get(); check(r&&r->body=="abc","item8 post_async"); }
 // 8: callback async
 { std::atomic<bool> done{false}; std::string body; cli.get_async("/hello",{},{},[&](std::optional<ClientResponse> r){ if(r) body=r->body; done=true; });
   for(int i=0;i<100&&!done.load();++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
   check(done.load()&&body=="hi","item8 callback get_async"); }
 // 10: socket hook fired
 check(sock_calls.load()>0,"item10 socket_option hook fired",std::to_string(sock_calls.load()));

 // 12: multi-mount isolation + precompressed (raw client to avoid auto-decompress confusion)
 Client raw("http://127.0.0.1:18231"); raw.timeout(std::chrono::seconds(5)).accept_compressed(false);
 { auto r=raw.get("/static-a/hello.txt",{{"Accept-Encoding","gzip"}});
   check(r&&r->body=="GZIPPED"&&r->header("content-encoding")=="gzip","item12 precompressed .gz","status="+(r?std::to_string(r->status):std::string("null"))+" enc="+(r?std::string(r->header("content-encoding")):std::string()));
   check(r&&r->header("content-type").find("text/plain")!=std::string::npos,"item12 content-type from base file"); }
 { auto r=raw.get("/static-a/hello.txt",{{"Accept-Encoding","br, gzip"}});
   check(r&&r->body=="BROTLIED"&&r->header("content-encoding")=="br","item12 prefers .br"); }
 { auto r=raw.get("/static-b/hello.txt");
   check(r&&r->body=="BBB","item12 second mount isolated"); }
 { auto r=raw.get("/static-a/../b/hello.txt");
   check(!r||r->status==403||r->status==404,"item12 traversal still blocked"); }

 // 12 regression: q=0 must refuse, substring lookalikes must not match
 { auto r=raw.get("/static-a/hello.txt",{{"Accept-Encoding","gzip;q=0"}});
   check(r&&r->body=="AAA","item12 q=0 refused"); }
 { auto r=raw.get("/static-a/hello.txt",{{"Accept-Encoding","xgzip, xbr"}});
   check(r&&r->body=="AAA","item12 no substring false-positive"); }
 // 9: streaming admission path still works (stream_post route)
 { auto r=cli.post("/upload","data","text/plain");
   check(r&&(r->body=="up"||r->status==200),"item9 streaming admit"); }

 // 9: getters
 check(srv.max_connections()==100&&srv.keep_alive_requests()==100&&srv.connection_count()>=0,"item9 knob getters/setters");
 check(srv.in_flight_requests()>=0,"item9 in_flight probe");

 srv.stop(); th.join();
 std::error_code ec; std::filesystem::remove_all(tmp,ec);
 std::printf("\n%d passed, %d failed\n",g_pass,g_fail);
 return g_fail==0?0:1;
}
