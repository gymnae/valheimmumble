#include <algorithm>
// End-to-end test: loads the built plugin like Mumble does, with a fake Mumble API and a fake Valheim
// server mod on a local TCP port. Linux only. Run via tests/run_tests.sh.
#include "MumblePlugin.h"
#include "Protocol.h"
#include "Settings.h"
#include <dlfcn.h>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <atomic>
#include <mutex>
#include <thread>
#include <chrono>
#include <string>
#include <vector>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
using namespace std::chrono_literals;
static int fails = 0;
#define CHECK(c, msg) do { bool _ok = (c); printf("%s %s\n", _ok ? "  ok  " : "  FAIL", msg); if(!_ok) fails++; } while(0)

static std::string g_desc; static std::vector<std::string> logs;
static const char* dupstr(const std::string&s){ return strdup(s.c_str()); }
static mumble_error_t f_log(mumble_plugin_id_t, const char*m){ printf("    [log] %s\n", m); logs.push_back(m); return MUMBLE_STATUS_OK; }
static mumble_error_t f_set(mumble_plugin_id_t, mumble_settings_key_t k, double*v){ *v = k==MUMBLE_SK_AUDIO_OUTPUT_PA_MINIMUM_DISTANCE?2: k==MUMBLE_SK_AUDIO_OUTPUT_PA_MAXIMUM_DISTANCE?60: 0.3; return MUMBLE_STATUS_OK; }
static mumble_error_t f_conn(mumble_plugin_id_t, mumble_connection_t*c){*c=1;return MUMBLE_STATUS_OK;}
static mumble_error_t f_sync(mumble_plugin_id_t, mumble_connection_t, bool*s){*s=true;return MUMBLE_STATUS_OK;}
static mumble_error_t f_self(mumble_plugin_id_t, mumble_connection_t, mumble_userid_t*u){*u=1;return MUMBLE_STATUS_OK;}
static mumble_error_t f_chan(mumble_plugin_id_t, mumble_connection_t, mumble_userid_t, mumble_channelid_t*c){*c=5;return MUMBLE_STATUS_OK;}
static mumble_error_t f_users(mumble_plugin_id_t, mumble_connection_t, mumble_channelid_t, mumble_userid_t**l, size_t*n){
  *l=(mumble_userid_t*)malloc(5*sizeof(mumble_userid_t)); for(int i=0;i<5;i++)(*l)[i]=i+1; *n=5; return MUMBLE_STATUS_OK;}
static mumble_error_t f_uname(mumble_plugin_id_t, mumble_connection_t, mumble_userid_t u, const char**n){
  const char* names[]={"","Ragnar","bjorn","Sigrid","xX_gamer_Xx","Nobody"}; *n=dupstr(names[u]); return MUMBLE_STATUS_OK;}
static mumble_error_t f_desc(mumble_plugin_id_t, mumble_connection_t, mumble_channelid_t ch, const char**d){
  *d = dupstr(ch==0 ? "<p>Welcome</p>" : g_desc); return MUMBLE_STATUS_OK;}
static mumble_error_t f_cname(mumble_plugin_id_t, mumble_connection_t, mumble_channelid_t ch, const char**n){
  *n = dupstr(ch==0 ? "Root" : "Valheim"); return MUMBLE_STATUS_OK;}
static mumble_error_t f_free(mumble_plugin_id_t, const void*p){free((void*)p);return MUMBLE_STATUS_OK;}
static std::vector<uint8_t> sent; static std::string sentId;
static mumble_error_t f_send(mumble_plugin_id_t, mumble_connection_t, const mumble_userid_t*,size_t,const uint8_t*d,size_t len,const char*id){ sent.assign(d,d+len); sentId=id; return MUMBLE_STATUS_OK;}
template<class T> T sym(void*h,const char*n){ void*p=dlsym(h,n); if(!p){printf("missing %s\n",n);exit(1);} return (T)p; }

static MumbleAPI fakeApi(){
  MumbleAPI api{}; api.log=f_log; api.getMumbleSetting_double=f_set; api.getActiveServerConnection=f_conn; api.isConnectionSynchronized=f_sync;
  api.getLocalUserID=f_self; api.getChannelOfUser=f_chan; api.getUsersInChannel=f_users; api.freeMemory=f_free; api.sendData=f_send;
  api.getUserName=f_uname; api.getChannelDescription=f_desc; api.getChannelName=f_cname; return api; }

// ---- fake X server: just enough protocol for libxcb to read the keyboard ----
struct FakeX11 {
  std::mutex m; uint8_t keys[32]={}; std::atomic<int> queries{0}; std::atomic<bool> quit{false}; int lfd, display=0; std::thread t;
  FakeX11(){ lfd=socket(AF_INET,SOCK_STREAM,0); sockaddr_in sa{}; sa.sin_family=AF_INET; sa.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    for(display=100;display<2000;display++){ sa.sin_port=htons(6000+display); if(!bind(lfd,(sockaddr*)&sa,sizeof sa)) break; } listen(lfd,4); t=std::thread([this]{run();}); }
  ~FakeX11(){ stop(); }
  void stop(){ quit=true; if(t.joinable()){ t.join(); close(lfd); } }
  void set(int code,bool down){ std::lock_guard<std::mutex> l(m); if(down) keys[code/8]|=1<<(code%8); else keys[code/8]&=~(1<<(code%8)); }
  static bool rd(int c,uint8_t*b,size_t n){ while(n){ ssize_t r=recv(c,b,n,0); if(r<=0) return false; b+=r; n-=r; } return true; }
  bool wait(int fd){ while(!quit){ fd_set s; FD_ZERO(&s); FD_SET(fd,&s); timeval tv{0,50000}; if(select(fd+1,&s,0,0,&tv)>0) return true; } return false; }
  void run(){ while(wait(lfd)){ int c=accept(lfd,0,0); if(c>=0){ serve(c); close(c); } } }
  void serve(int c){
    uint8_t h[12]; if(!rd(c,h,12)) return; uint16_t an,ad; memcpy(&an,h+6,2); memcpy(&ad,h+8,2); std::vector<uint8_t> auth(((an+3)&~3)+((ad+3)&~3)); if(!auth.empty()&&!rd(c,auth.data(),auth.size())) return;
    uint8_t setup[40]={1,0,11,0,0,0,8,0}; setup[26]=0xff; setup[27]=0xff; setup[34]=8; setup[35]=255; send(c,setup,40,MSG_NOSIGNAL);
    uint16_t seq=0;
    while(wait(c)){
      uint8_t q[4]; if(!rd(c,q,4)) return; uint16_t len; memcpy(&len,q+2,2); std::vector<uint8_t> body(len*4-4); if(!body.empty()&&!rd(c,body.data(),body.size())) return; seq++;
      if(q[0]==101){ // GetKeyboardMapping: 2 keysyms per code
        int first=body[0], n=body[1]; std::vector<uint32_t> r(8+2*n); uint8_t*b=(uint8_t*)r.data(); b[0]=1; b[1]=2; memcpy(b+2,&seq,2); r[1]=2*n;
        for(int i=0;i<n;i++){ if(first+i==74) r[8+2*i]=0xffc5; if(first+i==37) r[8+2*i]=0xffe3; if(first+i==27){ r[8+2*i]='r'; r[9+2*i]='R'; } } send(c,b,r.size()*4,MSG_NOSIGNAL);
      } else if(q[0]==44){ queries++; uint8_t r[40]={1,0}; memcpy(r+2,&seq,2); r[4]=2; { std::lock_guard<std::mutex> l(m); memcpy(r+8,keys,32); } send(c,r,40,MSG_NOSIGNAL); }
    } }
};
static FakeX11*g_x=nullptr;

// ---- fake Valheim server ----
struct P{std::string n; float x,y,z;};
struct FakeServer {
  std::string key, context; std::vector<P> players; // players: guarded by m
  std::atomic<uint8_t> doppler{255}; // the snapshot's doppler byte; 255 = off
  std::mutex m; std::atomic<bool> stop{false}; std::atomic<int> authed{0}, rejected{0};
  int lfd=-1, port=0; std::thread t;
  FakeServer(std::string k, std::string c, std::vector<P> p):key(k),context(c),players(p){
    lfd=socket(AF_INET,SOCK_STREAM,0); int one=1; setsockopt(lfd,SOL_SOCKET,SO_REUSEADDR,&one,sizeof one);
    sockaddr_in sa{}; sa.sin_family=AF_INET; sa.sin_addr.s_addr=htonl(INADDR_LOOPBACK); bind(lfd,(sockaddr*)&sa,sizeof sa); listen(lfd,4);
    socklen_t sl=sizeof sa; getsockname(lfd,(sockaddr*)&sa,&sl); port=ntohs(sa.sin_port); t=std::thread([this]{run();}); }
  ~FakeServer(){ shutdown(); }
  void set(std::vector<P> p){ std::lock_guard<std::mutex> l(m); players=p; }
  void shutdown(){ stop=true; if(t.joinable()){ t.join(); close(lfd); } }
  void run();
};
void FakeServer::run(){
  while(!stop){
    fd_set fs; FD_ZERO(&fs); FD_SET(lfd,&fs); timeval tv{0,100000};
    if(select(lfd+1,&fs,0,0,&tv)<=0) continue;
    int c=accept(lfd,0,0); if(c<0) continue;
    uint8_t buf[1100]; int got=0; timeval rt{2,0}; setsockopt(c,SOL_SOCKET,SO_RCVTIMEO,&rt,sizeof rt);
    while(got<4){ int n=recv(c,buf+got,sizeof buf-got,0); if(n<=0)break; got+=n; }
    uint32_t len; memcpy(&len,buf,4); while(got<4+(int)len){ int n=recv(c,buf+got,sizeof buf-got,0); if(n<=0)break; got+=n; }
    vr::Reader r(buf+4,len); uint32_t m; uint16_t v; std::string k; r.get(m); r.get(v); r.str(k);
    if(m!=vr::kHelloMagic || k!=key){ rejected++; close(c); continue; }
    authed++;
    while(!stop){
      vr::Writer w; w.put(vr::kSnapshotMagic); w.put(vr::kVersion); w.put(uint16_t(0)); w.str(context);
      float rf[7]={30,60,0.035f,4,1,0.7f,4}; for(float x:rf) w.put(x); uint8_t fl[4]={1,1,1,doppler}; for(auto b:fl) w.put(b);
      std::vector<P> ps; { std::lock_guard<std::mutex> l(this->m); ps=players; }
      w.put(uint16_t(ps.size())); float dir[3]={0,0,1}; for(auto&p:ps){ w.str(p.n); float pos[3]={p.x,p.y,p.z}; w.vec3(pos); w.vec3(dir);}
      auto f=w.framed(); if(send(c,f.data(),f.size(),MSG_NOSIGNAL)<=0) break; std::this_thread::sleep_for(50ms);
    }
    close(c);
  }
}

// Mimics Mumble's AudioOutputSpeech buffer (480 frames + 20 samples lookahead, unconsumed samples
// shifted to the front) and AudioOutput::mix's interaural delay, which reads up to 20 samples past
// the block. Returns the largest mismatch between the delayed ear and the undelayed ear shifted by
// 20 samples: 0 if every sample both ears hear went through the plugin exactly once.
static float itdMismatch(bool(*audio)(float*,uint32_t,uint16_t,uint32_t,bool,mumble_userid_t), mumble_userid_t u){
  const unsigned F=480, D=20; std::vector<float> buf(4*F), ear0, earD; unsigned filled=0, consume=0; long t=0;
  for(int b=0;b<100;b++){
    for(unsigned i=consume;i<filled;i++) buf[i-consume]=buf[i]; filled-=consume; consume=F;
    while(filled<F+D){ for(unsigned i=0;i<F;i++,t++) buf[filled+i]=0.1f*sinf(t*2*3.14159f*300/48000); filled+=F; }
    audio(buf.data(),F,1,48000,true,u);
    for(unsigned i=0;i<F;i++){ ear0.push_back(buf[i]); earD.push_back(buf[i+D]); }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  float worst=0; for(size_t i=F*5;i+D<ear0.size();i++) worst=std::max(worst,fabsf(earD[i]-ear0[i+D]));
  return worst;
}
static double gainDb(bool(*audio)(float*,uint32_t,uint16_t,uint32_t,bool,mumble_userid_t), mumble_userid_t u, bool*mod){
  double ein=0,eout=0; *mod=false;
  for(int b=0;b<150;b++){ std::vector<float> buf(480+20); for(int i=0;i<480;i++){ buf[i]=0.1f*sinf((b*480+i)*2*3.14159f*440/48000); ein+=buf[i]*buf[i]; }
    *mod|=audio(buf.data(),480,1,48000,true,u); for(float v:buf) eout+=v*v; }
  return 10*log10(eout/ein);
}

static bool logged(const std::string&s){ return std::any_of(logs.begin(),logs.end(),[&](const std::string&l){return l.find(s)!=std::string::npos;}); }
static long count(const std::string&s){ return std::count_if(logs.begin(),logs.end(),[&](const std::string&l){return l.find(s)!=std::string::npos;}); }
// The log must never name anybody but ourselves.
static void checkPrivacy(){ bool ok=true; for(std::string l:logs){ for(char&c:l) c=tolower(c);
  for(const char*n:{"bjorn","sigrid","astrid","xx_gamer_xx","nobody","hilda","ulf"}) if(l.find(n)!=std::string::npos){ ok=false; printf("        names another player: %s\n",l.c_str()); } }
  CHECK(ok && !logs.empty(), "log names no other player"); CHECK(!logged("settings file") && !logged("hearing") && !logged("Valheim server"), "no chatter"); }
int multiServer(const char*lib);
int ownNames(const char*lib);
void dopplerTests(void*h, FakeServer&srv);
void hotkeyTests(void*h, FakeServer&srv);

int main(int argc, char**argv){
  if(argc>2 && std::string(argv[2])=="multi") return multiServer(argv[1]);
  if(argc>2 && std::string(argv[2])=="names") return ownNames(argv[1]);
  printf("settings parsing:\n");
  using Eps=std::vector<vr::Endpoint>;
  auto a=vr::parseAddresses("play.example.com:47900/k3y"); CHECK((a==Eps{{"play.example.com",47900,"k3y"}}), "host:port/key");
  a=vr::parseAddresses("10.0.0.5"); CHECK((a==Eps{{"10.0.0.5",vr::kDefaultPort,""}}), "host only -> default port");
  CHECK(vr::parseAddresses("host:99999").empty() && vr::parseAddresses("").empty(), "bad port rejected");
  CHECK((vr::parseAddresses("h:1/a,b:2/c")==Eps{{"h",1,"a,b:2/c"}}), "commas and slashes in a key belong to the key");
  CHECK((vr::parseAddresses("::1/k")==Eps{{"::1",vr::kDefaultPort,"k"}}), "IPv6 literal");
  CHECK((vr::parseAddresses("h:1,2,3/k")==Eps{{"h",1,"k"},{"h",2,"k"},{"h",3,"k"}}), "several ports on one host");
  CHECK((vr::parseAddresses("h,2,g:3,4,h:2,99999,/k")==Eps{{"h",vr::kDefaultPort,"k"},{"h",2,"k"},{"g",3,"k"},{"g",4,"k"}}), "several hosts; duplicate, bad and empty entries skipped");
  a=vr::findChannelTags("<p>Valheim crew</p><p>valheim-radio=vh.example.org:47812/abc</p>"); CHECK((a==Eps{{"vh.example.org",47812,"abc"}}), "tag inside HTML");
  a=vr::findChannelTags("<p>valheim-radio=h:1,2/a</p><p>valheim-radio=g:3/b</p>"); CHECK((a==Eps{{"h",1,"a"},{"h",2,"a"},{"g",3,"b"}}), "several tags");
  CHECK(vr::findChannelTags("<p>nothing here</p>").empty(), "no tag");
  auto ini=vr::parseIni("[server]\naddress = 1.2.3.4:5000 ; comment\nkey=abc\n[player]\nname = Ragnar the Red\n[radio]\nstart=10\nsquelch=off\ndoppler=2\n");
  CHECK((ini.servers==Eps{{"1.2.3.4",5000,"abc"}}), "ini server");
  CHECK((vr::parseIni("[server]\nkey=k\naddress=h:1\n").servers==Eps{{"h",1,"k"}}) && (vr::parseIni("[server]\naddress=h:1/x\nkey=k\n").servers==Eps{{"h",1,"k"}}), "ini key before address, key line over inline key");
  CHECK((vr::parseIni("[server]\naddress=h:1,2\nkey=k\n").servers==Eps{{"h",1,"k"},{"h",2,"k"}}), "ini several servers, one key");
  CHECK((vr::parseIni("[server]\naddress=h:1\nkey=a\naddress=g:2\nkey=b\n").servers==Eps{{"h",1,"a"},{"g",2,"b"}}), "ini several servers, own keys");
  CHECK(ini.characterNames==std::vector<std::string>{"Ragnar the Red"} && ini.radio.start && *ini.radio.start==10 && ini.radio.squelch && !*ini.radio.squelch && ini.radio.doppler && *ini.radio.doppler==2, "ini player/radio");
  CHECK(vr::parseIni("").servers.empty() && vr::parseIni("").characterNames.empty() && vr::parseIni("[player]\nname=\n").characterNames.empty(), "empty ini");
  CHECK((vr::parseIni("[player]\nname = Ragnar the Red, Bjorn,, Ulf ; comment\nname=Hilda\n").characterNames==std::vector<std::string>{"Ragnar the Red","Bjorn","Ulf","Hilda"}), "ini several names");
  CHECK(vr::decodeDoppler(0)==1 && vr::decodeDoppler(255)==0 && vr::decodeDoppler(50)==1 && vr::decodeDoppler(150)==3, "doppler byte");

  auto hk=[](const char*t){ auto k=vr::parseHotkey(t); return k?std::pair<int,int>(k->key,k->mods):std::pair<int,int>(-1,0); };
  CHECK(hk("F8")==std::pair(MUMBLE_KC_F8+0,0) && hk("ctrl + Shift+r")==std::pair('R'+0,3) && hk("num5")==std::pair(1015,0) && hk("Page Up")==std::pair(MUMBLE_KC_PAGE_UP+0,0)
        && hk("7")==std::pair('7'+0,0) && hk("f19")==std::pair(MUMBLE_KC_F19+0,0) && hk("")==std::pair(0,0) && hk("none")==std::pair(0,0), "hotkey names");
  CHECK(hk("F20").first<0 && hk("F0").first<0 && hk("a+b").first<0 && hk("ctrl").first<0 && hk("ctrl+").first<0 && hk("bogus").first<0 && hk("num").first<0, "bad hotkeys rejected");
  CHECK(vr::parseIni("[hotkeys]\ntoggleRadio = F8 ; comment\n").toggleRadio==*vr::parseHotkey("F8") && vr::parseIni("[hotkeys]\ntoggleRadio=blah\n").badHotkey=="blah" && !vr::parseIni("").toggleRadio, "ini hotkey");
  FakeX11 x; g_x=&x; setenv("DISPLAY",("127.0.0.1:"+std::to_string(x.display)).c_str(),1);

  FakeServer srv("s3cret","valheim-test",{{"Ragnar",10,31.6f,5},{"Bjorn",10,31.6f,10},{"Sigrid",10,31.6f,95},{"Astrid",-80,31.6f,5}}); int port=srv.port;

  void*h=dlopen(argv[1],RTLD_NOW); if(!h){printf("%s\n",dlerror());return 1;}
  MumbleAPI api=fakeApi();
  g_desc = ""; // long description, not downloaded yet
  sym<void(*)(void*)>(h,"mumble_registerAPIFunctions")(&api);
  auto initPD=sym<uint8_t(*)(const char*const*,const uint64_t*,size_t)>(h,"mumble_initPositionalData");
  auto fetch=sym<bool(*)(float*,float*,float*,float*,float*,float*,const char**,const char**)>(h,"mumble_fetchPositionalData");
  auto recvData=sym<bool(*)(mumble_connection_t,mumble_userid_t,const uint8_t*,size_t,const char*)>(h,"mumble_onReceiveData");
  auto audio=sym<bool(*)(float*,uint32_t,uint16_t,uint32_t,bool,mumble_userid_t)>(h,"mumble_onAudioSourceFetched");

  printf("plugin, channel description not downloaded:\n");
  sym<mumble_error_t(*)(mumble_plugin_id_t)>(h,"mumble_init")(7);
  std::this_thread::sleep_for(1500ms);
  CHECK(std::any_of(logs.begin(),logs.end(),[](const std::string&l){return l.find("no game server address found (channel \"Valheim\": description empty")!=std::string::npos;}),
        "says why it isn't connecting");

  printf("plugin, wrong key in channel description:\n");
  g_desc = "<p>Our server. valheim-radio=127.0.0.1:" + std::to_string(port) + "/wrongkey</p>";
  std::this_thread::sleep_for(1500ms);
  CHECK(srv.rejected>0 && srv.authed==0, "server rejected wrong key");
  std::this_thread::sleep_for(6s); CHECK(srv.rejected>1 && count("no connection to game server")==1 && !logged("connected to game server"), "wrong key: reported once, not at every retry");
  CHECK(initPD(0,0,0)==MUMBLE_PDEC_ERROR_TEMP, "not linked");

  printf("plugin, correct key (description edited while running):\n");
  g_desc = "<p>Our server. valheim-radio=127.0.0.1:" + std::to_string(port) + "/s3cret</p>";
  std::this_thread::sleep_for(4500ms);
  CHECK(srv.authed==1, "connected with key");
  CHECK(initPD(0,0,0)==MUMBLE_PDEC_OK, "linked (Mumble name 'Ragnar' found in game)");
  float ap[3],ad[3],ax[3],cp[3],cd[3],cx[3]; const char*ctx,*id;
  bool ok=fetch(ap,ad,ax,cp,cd,cx,&ctx,&id);
  CHECK(ok && ap[0]==10 && ap[2]==5 && cp[1]==31.6f && ad[2]==1 && ax[1]==1 && std::string(ctx)=="valheim-test" && std::string(id)=="Ragnar", "positional data");
  std::this_thread::sleep_for(300ms); CHECK(count("Spielfunk: connected to game server 127.0.0.1:")==1 && count("Spielfunk: game connected, you are \"Ragnar\"")==1, "log: connected");

  bool mod; double g;
  g=gainDb(audio,2,&mod); printf("        bjorn gain %.2f dB\n", g); CHECK(fabs(g)<0.5, "user 'bjorn' 5 m away (case-insensitive match): about unchanged");
  g=gainDb(audio,3,&mod); printf("        sigrid gain %.1f dB\n", g); CHECK(mod && g>3, "user 'Sigrid' 90 m away: radio + volume compensation");
  float mm=itdMismatch(audio,3); printf("        interaural-delay mismatch %.6f\n", mm);
  CHECK(mm<1e-6f, "positional audio's ear delay reads only processed samples (no raw slivers)");
  g=gainDb(audio,4,&mod); CHECK(!mod, "user 'xX_gamer_Xx' (no matching character): untouched");
  auto ann=vr::makeNameAnnouncement("Astrid"); CHECK(recvData(1,4,ann.data(),ann.size(),vr::kNameDataID), "name announcement accepted");
  g=gainDb(audio,4,&mod); CHECK(mod, "after announcing 'Astrid' (90 m away): radio");
  CHECK(!recvData(1,4,(const uint8_t*)"x",1,"other-plugin"), "foreign plugin data ignored");

  dopplerTests(h, srv);
  hotkeyTests(h, srv);

  printf("server goes away:\n");
  srv.shutdown();
  std::this_thread::sleep_for(3500ms);
  CHECK(initPD(0,0,0)==MUMBLE_PDEC_ERROR_TEMP && !fetch(ap,ad,ax,cp,cd,cx,&ctx,&id), "unlinked after snapshots stop");
  std::this_thread::sleep_for(6s); CHECK(logged("lost the connection to game server") && logged("game disconnected") && count("cannot reach game server")==1, "log: disconnected, unreachable once");
  sym<void(*)()>(h,"mumble_shutdown")();
  checkPrivacy();
  printf("shutdown ok\n%s (%d failures)\n", fails? "FAILED":"ALL PASSED", fails);
  return fails!=0;
}

static void writeIni(const std::string&text){ std::string p=vr::settingsPath(); FILE*f=fopen(p.c_str(),"w"); fputs(text.c_str(),f); fclose(f);
  // poll() looks at the modification time in seconds
  static int n=0; timespec t[2]={{0,UTIME_NOW},{time(0)+100+10*n++,0}}; utimensat(AT_FDCWD,p.c_str(),t,0); }
static std::vector<float> mixVoice(void*h, mumble_userid_t u, int blocks, bool*modified);
void hotkeyTests(void*h, FakeServer&srv){
  FakeX11&x=*g_x; bool mod; const auto before=[&]{ std::lock_guard<std::mutex> l(srv.m); return srv.players; }();
  auto output=sym<bool(*)(float*,uint32_t,uint16_t,uint32_t)>(h,"mumble_onAudioOutputAboutToPlay");
  auto keyEvent=sym<void(*)(uint32_t,bool)>(h,"mumble_onKeyEvent");
  auto level=[&](mumble_userid_t u){ auto v=mixVoice(h,u,80,&mod); double e=0; for(int i=60*480;i<80*480;i++) e+=v[i]*v[i]; return 10*log10(e/(20*480)+1e-20); };
  auto beepHz=[&]{ int n=0; float last=0; bool any=false; for(int b=0;b<20;b++){ std::vector<float> m(960,0.f); any|=output(m.data(),480,2,48000); for(int i=0;i<480;i++){ if(last<=0&&m[2*i]>0) n++; last=m[2*i]; } } return any? n*8 : 0; };
  auto press=[&](int code){ x.set(code,true); std::this_thread::sleep_for(150ms); x.set(code,false); std::this_thread::sleep_for(150ms); };
  printf("hotkey:\n");
  CHECK(x.queries==0, "keyboard never read without a hotkey");
  srv.set({{"Ragnar",0,30,0},{"Bjorn",0,30,10},{"Sigrid",0,30,90},{"Astrid",0,30,45}});
  writeIni("[hotkeys]\ntoggleRadio = Ctrl+F8\n"); std::this_thread::sleep_for(2500ms);
  CHECK(x.queries>0, "reads the keyboard through libxcb"); beepHz();
  const double near0=level(2), far0=level(3), mid0=level(4);
  press(74); CHECK(beepHz()==0, "F8 without Ctrl: nothing");
  x.set(37,true); std::this_thread::sleep_for(100ms); press(74);
  int hz=beepHz(); printf("        beep %d Hz\n",hz); CHECK(abs(hz-520)<=16, "Ctrl+F8: low beep, radio off");
  const double near1=level(2), far1=level(3), mid1=level(4); printf("        10 m: %.1f -> %.1f dB, 45 m: %.1f -> %.1f dB, 90 m: %.1f -> %.1f dB\n",near0,near1,mid0,mid1,far0,far1);
  CHECK(fabs(near1-near0)<0.1, "nearby voice unchanged"); CHECK(far1<-90, "far voice silent"); CHECK(mid1<mid0-3 && mid1>mid0-20, "in between: fading");
  x.set(74,true); std::this_thread::sleep_for(1000ms); hz=beepHz(); CHECK(abs(hz-1040)<=16 && beepHz()==0, "held for a second: toggles once, high beep, radio on"); x.set(74,false);
  const double far2=level(3); CHECK(fabs(far2-far0)<1.5, "far voice back");
  { // toggle in the middle of a transmission
    std::thread t([&]{ std::this_thread::sleep_for(400ms); x.set(74,true); std::this_thread::sleep_for(100ms); x.set(74,false); }); auto v=mixVoice(h,3,250,&mod); t.join();
    auto e=[&](int a,int b){ double s=0; for(int i=a*48;i<b*48;i++) s+=v[i]*v[i]; return 10*log10(s/((b-a)*48)+1e-20); };
    double a=e(250,390), b=e(900,950), c=e(2400,2490); printf("        far voice before %.1f dB, 0.5 s after %.1f dB, 2 s after %.1f dB\n",a,b,c); CHECK(b<a-30 && c<-90, "switched off mid-sentence: fades out"); }
  beepHz(); x.set(37,false); std::this_thread::sleep_for(500ms);
  keyEvent(MUMBLE_KC_F8,true); keyEvent(MUMBLE_KC_F8,false); CHECK(beepHz()==0, "Mumble's key event without Ctrl: nothing");
  keyEvent(MUMBLE_KC_CONTROL,true); keyEvent(MUMBLE_KC_F8,true); keyEvent(MUMBLE_KC_F8,true); keyEvent(MUMBLE_KC_F8,false); CHECK(abs(beepHz()-1040)<=16, "Mumble's key event (Mumble has focus): radio on");
  std::this_thread::sleep_for(500ms); x.set(37,true); std::this_thread::sleep_for(60ms); x.set(74,true); keyEvent(MUMBLE_KC_F8,true); std::this_thread::sleep_for(150ms); x.set(74,false); keyEvent(MUMBLE_KC_F8,false); keyEvent(MUMBLE_KC_CONTROL,false); x.set(37,false);
  CHECK(abs(beepHz()-520)<=16, "seen both ways: toggles once");
  x.stop(); std::this_thread::sleep_for(300ms);
  keyEvent(MUMBLE_KC_CONTROL,true); keyEvent(MUMBLE_KC_F8,true); keyEvent(MUMBLE_KC_F8,false); keyEvent(MUMBLE_KC_CONTROL,false); CHECK(abs(beepHz()-1040)<=16, "X server gone: still alive, Mumble's key event works");
  std::this_thread::sleep_for(300ms); CHECK(logged("can't see the keyboard") && logged("radio switched off"), "logged");
  writeIni("[hotkeys]\ntoggleRadio = F99\n"); std::this_thread::sleep_for(2500ms); CHECK(logged("unknown key \"F99\""), "bad key explained");
  { std::lock_guard<std::mutex> l(srv.m); srv.players=before; } std::this_thread::sleep_for(200ms);
}

// A speaker's transmission through a fake Mumble mix (positional: ear gains and interaural offsets, buffer
// with lookahead). Returns the left ear, including 300 ms after Mumble dropped the voice.
static std::vector<float> mixVoice(void*h, mumble_userid_t u, int blocks, bool*modified){
  auto audio=sym<bool(*)(float*,uint32_t,uint16_t,uint32_t,bool,mumble_userid_t)>(h,"mumble_onAudioSourceFetched");
  auto output=sym<bool(*)(float*,uint32_t,uint16_t,uint32_t)>(h,"mumble_onAudioOutputAboutToPlay");
  const int F=480, D=20; std::vector<float> buf(F+D), left; long t=0; *modified=false;
  auto next=[&]{ float v=0.1f*sinf(t*2*3.14159265f*300/48000); t++; return v; };
  for(int i=0;i<D;i++) buf[i]=next();
  auto due=std::chrono::steady_clock::now();
  for(int b=0;b<blocks+30;b++){
    std::vector<float> mix(2*F,0.f);
    if(b<blocks){
      if(b) std::copy(buf.begin()+F,buf.end(),buf.begin());
      for(int i=0;i<F;i++) buf[D+i]=next();
      *modified|=audio(buf.data(),F,1,48000,true,u);
      for(int i=0;i<F;i++){ mix[2*i]=0.8f*buf[i+15]; mix[2*i+1]=0.3f*buf[i+4]; }
    }
    output(mix.data(),F,2,48000);
    for(int i=0;i<F;i++) left.push_back(mix[2*i]);
    std::this_thread::sleep_until(due+=10ms);
  }
  return left;
}
static float maxStep(const std::vector<float>&x){ float m=0; for(size_t i=1;i<x.size();i++) m=std::max(m,fabsf(x[i]-x[i-1])); return m; }
static int lastSound(const std::vector<float>&x){ int l=0; for(size_t i=0;i<x.size();i++) if(fabsf(x[i])>1e-3f) l=int(i); return l/48; } // ms

void dopplerTests(void*h, FakeServer&srv){
  bool mod; const auto before=[&]{ std::lock_guard<std::mutex> l(srv.m); return srv.players; }();
  const P me{"Ragnar",0,30,0}; auto bjornAt=[&](float z){ srv.set({me,{"Bjorn",0,30,z}}); };
  printf("doppler:\n");
  bjornAt(1.5f); std::this_thread::sleep_for(300ms);
  auto off=mixVoice(h,2,40,&mod); CHECK(!mod && lastSound(off)<=400, "off: close voice untouched, nothing after it ends");
  srv.doppler=0; std::this_thread::sleep_for(200ms);
  auto on=mixVoice(h,2,40,&mod); CHECK(mod, "server doesn't say (older mod): on");
  bjornAt(25); std::this_thread::sleep_for(300ms);
  on=mixVoice(h,2,40,&mod); int first=0; while(fabsf(on[first])<1e-3f) first++;
  printf("        25 m away: heard from %d to %d ms\n", first/48, lastSound(on));
  CHECK(abs(first/48-73)<=2 && abs(lastSound(on)-473)<=3, "delayed like sound in air, and the end isn't cut off");
  std::vector<float> joint(on.begin()+first+960,on.begin()+(473-10)*48); float amp=0; for(float v:joint) amp=std::max(amp,fabsf(v));
  CHECK(maxStep(joint)<amp*2*3.14159f*300/48000*1.1f, "no click where our tail takes over from Mumble");
  // the speaker comes towards us at 10 m/s while talking; measured once the motion is steady
  std::atomic<bool> done{false}; const auto t0=std::chrono::steady_clock::now();
  std::thread mover([&]{ while(!done){ float s=std::chrono::duration<float>(std::chrono::steady_clock::now()-t0).count(); bjornAt(std::max(1.f,29-10*s)); std::this_thread::sleep_for(10ms);} });
  auto run=mixVoice(h,2,250,&mod); done=true; mover.join();
  auto cycles=[&](int a,int b){ int n=0,f=-1,l=-1; for(int i=a*48;i<b*48;i++) if(run[i-1]<=0&&run[i]>0){ if(f<0)f=i; else n++; l=i; } return n*48000.0/(l-f); };
  double hz=cycles(1500,2500); printf("        300 Hz voice approaching at 10 m/s: %.1f Hz (expected %.1f)\n", hz, 300*(1+10/343.0));
  CHECK(fabs(hz-300*(1+10/343.0))<1.5, "pitch rises while someone approaches");
  srv.doppler=255; { std::lock_guard<std::mutex> l(srv.m); srv.players=before; } std::this_thread::sleep_for(300ms);
}

// Several Valheim servers in one channel description: the plugin follows the player between them.
int multiServer(const char*lib){
  const P me{"Ragnar",0,30,0}, meB{"Ragnar",500,30,0}, bjorn{"Bjorn",0,30,90}, sigrid{"Sigrid",500,30,90};
  FakeServer A("k1","ctx-a",{me,bjorn}), B("k1","ctx-b",{sigrid}), C("k2","ctx-c",{});
  int dead; { FakeServer d("","",{}); dead=d.port; } // nothing listens here any more
  auto tagAB="valheim-radio=127.0.0.1:"+std::to_string(dead)+","+std::to_string(A.port)+","+std::to_string(B.port)+"/k1";
  g_desc="<p>"+tagAB+"</p><p>valheim-radio=127.0.0.1:"+std::to_string(C.port)+"/k2</p>";

  void*h=dlopen(lib,RTLD_NOW); if(!h){printf("%s\n",dlerror());return 1;}
  MumbleAPI api=fakeApi();
  sym<void(*)(void*)>(h,"mumble_registerAPIFunctions")(&api);
  auto fetch=sym<bool(*)(float*,float*,float*,float*,float*,float*,const char**,const char**)>(h,"mumble_fetchPositionalData");
  auto audio=sym<bool(*)(float*,uint32_t,uint16_t,uint32_t,bool,mumble_userid_t)>(h,"mumble_onAudioSourceFetched");
  auto context=[&]{ float v[6][3]; const char*c,*id; return fetch(v[0],v[1],v[2],v[3],v[4],v[5],&c,&id) ? std::string(c) : std::string("-"); };
  auto becomes=[&](const std::string&want){ for(int i=0;i<100;i++){ if(context()==want) return true; std::this_thread::sleep_for(50ms); } return false; };
  bool mod;

  printf("several servers:\n");
  sym<mumble_error_t(*)(mumble_plugin_id_t)>(h,"mumble_init")(7);
  CHECK(becomes("ctx-a"), "found on server A (listed after one that is down)");
  std::this_thread::sleep_for(500ms);
  CHECK(A.authed==1 && B.authed==1 && C.authed==1 && A.rejected+B.rejected+C.rejected==0, "connected to all, each with its own key");
  gainDb(audio,2,&mod); CHECK(mod, "Bjorn, 90 m away on the same server: radio");
  gainDb(audio,3,&mod); CHECK(!mod, "Sigrid, on another server: untouched");

  B.set({meB,sigrid}); // A still lists us, as after a crash
  CHECK(becomes("ctx-b"), "joined B: the server joined last wins");
  gainDb(audio,3,&mod); CHECK(mod, "Sigrid, now on the same server: radio");
  A.set({bjorn}); std::this_thread::sleep_for(300ms);
  CHECK(context()=="ctx-b", "stays on B when A drops us");
  A.shutdown(); std::this_thread::sleep_for(500ms);
  CHECK(context()=="ctx-b", "stays on B when A goes down");

  B.set({sigrid}); CHECK(becomes("-"), "left B: unlinked");
  C.set({me}); CHECK(becomes("ctx-c"), "joined C (own tag and key)");
  g_desc="<p>"+tagAB+"</p>"; CHECK(becomes("-"), "C removed from the description: unlinked");
  std::this_thread::sleep_for(500ms);
  CHECK(B.authed==1, "B stayed connected through the edit");
  CHECK(!logged("same Context"), "no context warning for different contexts");

  FakeServer D("k1","ctx-d",{}), E("k1","ctx-d",{});
  g_desc="<p>valheim-radio=127.0.0.1:"+std::to_string(D.port)+","+std::to_string(E.port)+"/k1</p>";
  std::this_thread::sleep_for(4s);
  CHECK(logged("use the same Context"), "warns about servers sharing a context");

  sym<void(*)()>(h,"mumble_shutdown")();
  checkPrivacy();
  printf("shutdown ok\n%s (%d failures)\n", fails? "FAILED":"ALL PASSED", fails);
  return fails!=0;
}

// The ini has the name for one game; in another game we are called like in Mumble. And what the log says when we can't be found.
int ownNames(const char*lib){
  writeIni("[player]\nname = Viking, Skier\n");
  FakeServer srv("k","ctx",{{"RAGNAR",0,30,0},{"Bjorn",0,30,90}});
  g_desc="<p>valheim-radio=127.0.0.1:"+std::to_string(srv.port)+"/k</p>";
  void*h=dlopen(lib,RTLD_NOW); if(!h){printf("%s\n",dlerror());return 1;}
  MumbleAPI api=fakeApi();
  sym<void(*)(void*)>(h,"mumble_registerAPIFunctions")(&api);
  auto fetch=sym<bool(*)(float*,float*,float*,float*,float*,float*,const char**,const char**)>(h,"mumble_fetchPositionalData");
  auto audio=sym<bool(*)(float*,uint32_t,uint16_t,uint32_t,bool,mumble_userid_t)>(h,"mumble_onAudioSourceFetched");
  auto recvData=sym<bool(*)(mumble_connection_t,mumble_userid_t,const uint8_t*,size_t,const char*)>(h,"mumble_onReceiveData");
  auto identity=[&]{ float v[6][3]; const char*c,*id; return fetch(v[0],v[1],v[2],v[3],v[4],v[5],&c,&id) ? std::string(id) : std::string("-"); };
  auto becomes=[&](const std::string&want){ for(int i=0;i<60;i++){ if(identity()==want) return true; std::this_thread::sleep_for(50ms); } return false; };
  auto announces=[&](const std::string&want){ for(int i=0;i<30;i++){ std::string n; auto d=sent; if(sentId==vr::kNameDataID && vr::parseNameAnnouncement(d.data(),d.size(),n) && n==want) return true; std::this_thread::sleep_for(50ms); } return false; };
  bool mod;

  printf("name in the ini and Mumble name:\n");
  sym<mumble_error_t(*)(mumble_plugin_id_t)>(h,"mumble_init")(7);
  CHECK(becomes("Ragnar"), "nobody has the ini's name: found by the Mumble name");
  CHECK(announces("Ragnar"), "tells the others the name it was found by");
  srv.set({{"Skier",0,30,0},{"Ragnar",500,30,0},{"Bjorn",0,30,90}});
  CHECK(becomes("Skier") && announces("Skier"), "the second name of the list goes before the Mumble name; the others hear of it");
  auto ann=vr::makeNameAnnouncement("Ulf"); recvData(1,2,ann.data(),ann.size(),vr::kNameDataID);
  gainDb(audio,2,&mod); CHECK(mod, "a speaker who announced a name nobody has: found by the Mumble name");
  srv.set({{"Ragnar",500,30,0},{"Skier",500,30,0},{"Viking",0,30,0},{"Bjorn",0,30,1},{"Ulf",0,30,90}});
  CHECK(becomes("Viking") && announces("Viking"), "all names are there: the first of the list wins");
  std::this_thread::sleep_for(500ms); CHECK(gainDb(audio,2,&mod)>3, "both names of a speaker are there: the announced one wins");

  for(int i=0;i<120;i++){ identity(); std::this_thread::sleep_for(100ms); }
  CHECK(!logged("Mumble doesn't ask"), "no warning while Mumble asks for the position");
  std::this_thread::sleep_for(10500ms);
  CHECK(count("Mumble doesn't ask")==1, "warns once when Mumble doesn't ask for the position");
  CHECK(!logged("no player called"), "nothing about names while found");

  srv.set({{"Hilda",0,30,0},{"Bjorn",0,30,1}}); std::this_thread::sleep_for(4s);
  CHECK(logged("game disconnected") && !logged("no player called"), "left the game, others still there: no complaint about the name");
  writeIni("[player]\nname = Viking, Skipper\n"); std::this_thread::sleep_for(7s);
  CHECK(logged("no player called \"Viking\" or \"Skipper\" or \"Ragnar\" in the game"), "never found under these names: says so");
  srv.set({{"Hilda",0,30,0}}); std::this_thread::sleep_for(4s); srv.set({}); std::this_thread::sleep_for(1s); srv.set({{"Ulf",0,30,0}}); std::this_thread::sleep_for(4s);
  CHECK(count("no player called")==1, "others come and go: not repeated");

  sym<void(*)()>(h,"mumble_shutdown")();
  checkPrivacy();
  printf("shutdown ok\n%s (%d failures)\n", fails? "FAILED":"ALL PASSED", fails);
  return fails!=0;
}
