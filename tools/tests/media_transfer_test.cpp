#include "core/media_transfer.hpp"
#include "core/json.hpp"
#include <cassert>
#include <functional>
#include <iostream>
#include <sys/resource.h>
#include <sys/statvfs.h>
#include <csignal>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <thread>
// Stands in for the system's: on the Wii U the count reads the card's whole allocation table and can't be interrupted (25 s on a big card).
extern "C" int statvfs(const char*,struct statvfs* out){
 if(const char* s=getenv("SLOW_COUNT"))std::this_thread::sleep_for(std::chrono::milliseconds(atoi(s)));
 *out={};out->f_frsize=out->f_bsize=4096;out->f_bavail=1000000;return 0;
}
static double ms_of(const std::function<void()>& what){
 const auto t=std::chrono::steady_clock::now();what();
 return std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t).count();
}
int main(int argc,char**argv){
 assert(argc==2);
 assert(media_transfer::valid_name("My video.mp4"));
 assert(media_transfer::valid_name("字幕.srt"));
 for(const char* s:{"Anime","Season 1","字幕"}) assert(media_transfer::valid_folder(s));
 for(const char* s:{"","..",".hidden","a/b","a\\b","bad:name","trailing.","trailing ","tab\t"}) assert(!media_transfer::valid_folder(s));
 assert(media_transfer::valid_upload_id("0123456789abcdef")&&!media_transfer::valid_upload_id("short")&&!media_transfer::valid_upload_id("0123456789ABCDEF")&&!media_transfer::valid_upload_id(std::string(65,'a')));
 for(const char* s:{"../bad.mp4","/bad.mp4",".hidden.mp4","file.wuhb","x.json","bad:movie.mp4","bad\\movie.mp4","bad\r.mp4"}) assert(!media_transfer::valid_name(s));
 {   // a folder that can't be made: said, and no address any more
  media_transfer::Server none("/dev/null/Received");
  for(int i=0;i<200&&!none.url().empty();++i)std::this_thread::sleep_for(std::chrono::milliseconds(10));
  assert(none.url().empty()&&!none.status().error.empty());
 }
 auto held=std::make_unique<media_transfer::Server>(argv[1]);assert(!held->url().empty());std::cout<<held->url()<<std::endl;
 struct rlimit original{};getrlimit(RLIMIT_FSIZE,&original);signal(SIGXFSZ,SIG_IGN);
 std::string command;
 while(std::getline(std::cin,command)){
  if(command=="quit")break;
  if(command=="reopen"){ // left and opened again, as the page is
   const double leave=ms_of([&]{held.reset();}),open=ms_of([&]{held=std::make_unique<media_transfer::Server>(argv[1]);});
   std::cerr<<"left in "<<leave<<" ms, opened in "<<open<<" ms\n";assert(leave<200&&open<200);
   std::cout<<held->url()<<std::endl;continue;
  }
  if(command=="cancel")held->cancel();
  if(command=="limit"){auto limited=original;limited.rlim_cur=131072;setrlimit(RLIMIT_FSIZE,&limited);}
  if(command=="unlimit")setrlimit(RLIMIT_FSIZE,&original);
  auto s=held->status();json::Doc d(json_pack("{s:b,s:I,s:I,s:i,s:I,s:i,s:i,s:b,s:f,s:f,s:s,s:s,s:s}","active",s.active,"received",(json_int_t)s.received,"total",(json_int_t)s.total,"completed",s.completed,
   "resumed_from",(json_int_t)s.resumed_from,"queue_index",s.queue_index,"queue_count",s.queue_count,"interrupted",s.interrupted,"speed",s.bytes_per_second,"seconds_left",s.seconds_left,
   "folder",s.folder.c_str(),"saved_name",s.saved_name.c_str(),"error",s.error.c_str()));std::cout<<json::dump(d.get())<<std::endl;
 }
 // Closing: destroying it never waits, and shutdown() says when its thread is really gone.
 const double leave=ms_of([&]{held.reset();});
 if(getenv("STILL_COUNTING"))assert(!media_transfer::shutdown(100));
 assert(media_transfer::shutdown(6000));
 std::cout<<"closed "<<leave<<std::endl;assert(leave<200);
}
