#include <winsock2.h>
#include <ws2tcpip.h>
#include <Windows.h>
#include "uevr/Plugin.hpp"
#include "Telemetry.hpp"
#include "SimHub.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

using API=uevr::API;
using Object=API::UObject;
namespace {
bool copy_memory(const void* src,void* dst,size_t size) {
    if(!src) return false;
    __try { std::memcpy(dst,src,size);return true; }
    __except(EXCEPTION_EXECUTE_HANDLER) { return false; }
}
template<class T> bool read(Object* o,const wchar_t* name,T& result) {
    return o&&copy_memory(o->get_property_data(name),&result,sizeof(T));
}
// Property existence and type are checked before optional reads. Required data
// never falls back to an actor or camera transform.
bool getter(Object* o,const wchar_t* name,bool fallback=false) {
    if(!o) return fallback;
    auto fn=o->get_class()->find_function(name);
    if(!fn||fn->get_properties_size()>256) return fallback;
    auto ret=fn->find_property(L"ReturnValue");
    if(!ret||ret->get_class()->get_name()!=L"BoolProperty") return fallback;
    std::array<uint8_t,256> params{};
    o->process_event(fn,params.data());
    return reinterpret_cast<API::FBoolProperty*>(ret)->get_value_from_object(params.data());
}
bool paused(Object* context) {
    auto cls=API::get()->find_uobject<API::UClass>(L"Class /Script/Engine.GameplayStatics");
    if(!cls) return true; // fail closed until the engine is ready
    auto fn=cls->find_function(L"IsGamePaused");
    if(!fn||fn->get_properties_size()>256) return true;
    auto arg=fn->find_property(L"WorldContextObject"),ret=fn->find_property(L"ReturnValue");
    if(!arg||!ret) return true;
    std::array<uint8_t,256> params{};
    std::memcpy(params.data()+arg->get_offset(),&context,sizeof(context));
    cls->get_class_default_object()->process_event(fn,params.data());
    return reinterpret_cast<API::FBoolProperty*>(ret)->get_value_from_object(params.data());
}
struct Transform { gr::Quat rotation;gr::Vec3 translation;double pad;gr::Vec3 scale;double pad2; };
static_assert(sizeof(Transform)==96);

// Why a sample was rejected. Reported in the status JSON and logged to UEVR's log
// whenever it changes, so a game update that moves things shows exactly what broke.
enum class Stage:int { Ok,NoPawn,NoVehicleClass,NotVehiclePawn,NoStateProperty,StateNull,StateNotValid,
                       VelocityLayout,TransformLayout,ReadFailed,Exception,Count };
const char* stage_name(Stage s) {
    static const char* names[]={"ok","no_pawn","no_vehiclepawn_class","pawn_not_vehiclepawn",
        "no_vehiclestate_property","vehiclestate_null","vehiclestate_not_valid","velocity_layout",
        "transform_layout","read_failed","exception"};
    auto i=static_cast<int>(s);return i>=0&&i<static_cast<int>(Stage::Count)?names[i]:"unknown";
}

// A block of reflected data: either a UObject (base==object) or an inline struct
// (base points into its owner, object==nullptr). Fields are found by name through
// reflection, so both layouts read the same way.
struct Source { uint8_t* base{};API::UStruct* type{};Object* object{}; };
std::wstring kind(API::FProperty* p) {
    if(!p)return L"missing";
    auto c=p->get_class();return c?c->get_name():L"?";
}
bool is_object_kind(const std::wstring& k) { return k==L"ObjectProperty"||k==L"ObjectPtrProperty"; }
API::FProperty* prop(const Source& s,const wchar_t* name) { return s.type?s.type->find_property(name):nullptr; }
template<class T> bool field(const Source& s,const wchar_t* name,T& result) {
    auto p=prop(s,name);
    return p&&s.base&&copy_memory(s.base+p->get_offset(),&result,sizeof(T));
}
// Float or double, whichever this build uses.
float num(const Source& s,const wchar_t* name) {
    auto p=prop(s,name);if(!p||!s.base)return 0;
    auto k=kind(p);double v{};
    if(k==L"FloatProperty"){float f{};if(!copy_memory(s.base+p->get_offset(),&f,sizeof f))return 0;v=f;}
    else if(k==L"DoubleProperty"){if(!copy_memory(s.base+p->get_offset(),&v,sizeof v))return 0;}
    else if(k==L"IntProperty"){int32_t i{};if(!copy_memory(s.base+p->get_offset(),&i,sizeof i))return 0;v=i;}
    else return 0;
    return std::isfinite(v)?static_cast<float>(v):0;
}
uint8_t byte_field(const Source& s,const wchar_t* name) { uint8_t v{};field(s,name,v);return v; }
// 1/0 for a bool property, -1 if it doesn't exist.
int flag(const Source& s,const wchar_t* name) {
    auto p=prop(s,name);
    if(!p||!s.base||kind(p)!=L"BoolProperty")return -1;
    return reinterpret_cast<API::FBoolProperty*>(p)->get_value_from_object(s.base)?1:0;
}
int struct_size(API::FProperty* p) {
    if(!p||kind(p)!=L"StructProperty")return -1;
    auto st=reinterpret_cast<API::FStructProperty*>(p)->get_struct();
    return st?st->get_properties_size():-1;
}

// Finding the vehicle. Normally the local pawn IS the VehiclePawn. If a build possesses
// something else (a driver or wrapper pawn), look one reference away, on the pawn and on
// the player controller. The property that worked is cached so the scan rarely runs.
struct VehicleLink { int owner{-1};int32_t offset{-1}; }; // owner 0=pawn, 1=controller
VehicleLink g_link{};uint64_t g_nextScan{};
Object* follow(Object* owner,int32_t offset) {
    Object* o{};
    return owner&&copy_memory(reinterpret_cast<uint8_t*>(owner)+offset,&o,sizeof o)?o:nullptr;
}
Object* scan_for(Object* owner,API::UClass* cls,int32_t* offsetOut) {
    if(!owner)return nullptr;
    for(API::UStruct* s=owner->get_class();s;s=s->get_super()) {
        for(auto f=s->get_child_properties();f;f=f->get_next()) {
            auto p=reinterpret_cast<API::FProperty*>(f);
            if(!is_object_kind(kind(p)))continue;
            auto o=follow(owner,p->get_offset());
            if(o&&o!=owner&&o->is_a(cls)){*offsetOut=p->get_offset();return o;}
        }
    }
    return nullptr;
}
Object* find_vehicle(API::UClass* cls,Stage& stage) {
    auto& api=API::get();
    auto pawn=api->get_local_pawn(0);
    if(pawn&&pawn->is_a(cls))return pawn;
    Object* owners[2]={pawn,api->get_player_controller(0)};
    if(g_link.owner>=0) {
        auto o=follow(owners[g_link.owner],g_link.offset);
        if(o&&o->is_a(cls))return o;
    }
    auto now=GetTickCount64();
    if(now>=g_nextScan) {
        g_nextScan=now+1000;
        for(int i=0;i<2;++i) {
            int32_t off{};
            if(auto o=scan_for(owners[i],cls,&off)){g_link={i,off};return o;}
        }
    }
    stage=pawn?Stage::NotVehiclePawn:Stage::NoPawn;
    return nullptr;
}
// VehicleState as an object pointer (v1.0.0 builds) or an inline struct.
bool resolve_state(Object* vehicle,Source& out,Stage& stage) {
    auto p=vehicle->get_class()->find_property(L"VehicleState");
    if(!p){stage=Stage::NoStateProperty;return false;}
    auto k=kind(p);auto at=reinterpret_cast<uint8_t*>(vehicle)+p->get_offset();
    if(is_object_kind(k)) {
        Object* st{};
        if(!copy_memory(at,&st,sizeof st)||!st){stage=Stage::StateNull;return false;}
        out={reinterpret_cast<uint8_t*>(st),st->get_class(),st};return true;
    }
    if(k==L"StructProperty") {
        out={at,reinterpret_cast<API::FStructProperty*>(p)->get_struct(),nullptr};
        if(!out.type){stage=Stage::NoStateProperty;return false;}
        return true;
    }
    stage=Stage::NoStateProperty;return false;
}
// Last control-gate inputs, for the status file (OutputActive=0 with FrameValid=1).
std::atomic<int> g_mode{-1},g_source{-1},g_local{-1};
const wchar_t* kValidNames[]={L"Valid",L"bValid",L"bIsValid",L"IsValid"};

bool sample_game(gr::Sample* out,float dt,Stage& stage) {
    auto cls=API::get()->find_uobject<API::UClass>(L"Class /Script/Griffin.VehiclePawn");
    if(!cls){stage=Stage::NoVehicleClass;return false;}
    auto pawn=find_vehicle(cls,stage);
    if(!pawn)return false;
    Source state{};
    if(!resolve_state(pawn,state,stage))return false;
    // A missing flag (renamed in a later build) is not a rejection: the sampler still
    // rejects non-finite values and broken rotations.
    for(auto name:kValidNames) {
        int v=flag(state,name);
        if(v==0){stage=Stage::StateNotValid;return false;}
        if(v==1)break;
    }
    // Verify the UE5 double layouts before reading. Do not use fixed game offsets.
    for(const auto* name:{L"Velocity",L"AngularVelocity"})
        if(struct_size(prop(state,name))!=static_cast<int>(sizeof(gr::Vec3))){stage=Stage::VelocityLayout;return false;}
    if(struct_size(prop(state,L"VehicleTransform"))!=static_cast<int>(sizeof(Transform))){stage=Stage::TransformLayout;return false;}
    Transform transform{};gr::Vec3 velocity{},angular{};
    if(!field(state,L"VehicleTransform",transform)||!field(state,L"Velocity",velocity)||!field(state,L"AngularVelocity",angular)) {
        stage=Stage::ReadFailed;return false;
    }
    out->identity=reinterpret_cast<uint64_t>(state.base);
    out->valid=true;out->dt=dt;
    out->paused=paused(pawn);
    out->cinematic=getter(pawn,L"IsUnderCinematicControl",true);
    uint8_t mode{},source{};
    read(pawn,L"InputMode",mode);read(pawn,L"InputSource",source);
    // Enum values from the live Griffin SDK: Racing=3, PlayFromHere=4, Player=1.
    // The getter accounts for AI overrides after race finish or cinematics.
    auto fn=pawn->get_class()->find_function(L"GetCurrentInputSource");
    if(fn&&fn->get_properties_size()<=256) {
        auto ret=fn->find_property(L"ReturnValue");
        if(ret) {std::array<uint8_t,256> params{};pawn->process_event(fn,params.data());source=params[ret->get_offset()];}
    }
    // If the vehicle was found through a reference, it may not be the possessed pawn
    // itself; then the possessed pawn answers "locally controlled".
    auto possessed=API::get()->get_local_pawn(0);
    bool local=getter(pawn,L"IsLocallyControlled",false)||
               (possessed&&possessed!=pawn&&getter(possessed,L"IsLocallyControlled",false));
    g_mode=mode;g_source=source;g_local=local;
    out->controlled=(source==1)&&(mode==3||mode==4)&&local;
    out->position=transform.translation*0.01;out->velocity=velocity*0.01;
    out->rotation=transform.rotation;out->angularVelocity=angular;
    out->throttle=num(state,L"Throttle");out->brake=num(state,L"Brake");out->steering=num(state,L"SteeringInput");
    out->rpm=num(state,L"RPM");out->rpmRatio=num(state,L"RPMScale");
    out->ramjetHeat=num(state,L"RamjetHeat");
    // The game spells it "Arcehtype"; accept the corrected name too.
    uint8_t archetype=prop(state,L"VehicleArcehtype")?byte_field(state,L"VehicleArcehtype"):byte_field(state,L"VehicleArchetype");
    out->vehicleArchetype=archetype;out->inputMode=mode;
    out->boostState=byte_field(state,L"BoostState");out->landingState=byte_field(state,L"LandingState");
    // These are functions on a state object; an inline struct has no functions.
    if(state.object) {
        out->boost=getter(state.object,L"IsAfterburning")||getter(state.object,L"IsRamjetting");
        out->airborne=getter(state.object,L"IsInAir");
    }
    stage=Stage::Ok;
    return true;
}
bool sample_guarded(gr::Sample* out,float dt,Stage* stage) {
    __try {return sample_game(out,dt,*stage);}
    __except(EXCEPTION_EXECUTE_HANDLER) {*stage=Stage::Exception;return false;}
}

// What the reflection checks actually found, for the log and status file. Runs only
// when the failure reason changes (and at most every 5 s), never on every tick.
std::string narrow(const std::wstring& w) {
    if(w.empty())return {};
    int n=WideCharToMultiByte(CP_UTF8,0,w.data(),static_cast<int>(w.size()),nullptr,0,nullptr,nullptr);
    std::string s(static_cast<size_t>(n),'\0');
    WideCharToMultiByte(CP_UTF8,0,w.data(),static_cast<int>(w.size()),s.data(),n,nullptr,nullptr);
    return s;
}
std::wstring struct_name(API::FProperty* p) {
    if(!p||kind(p)!=L"StructProperty")return L"";
    auto st=reinterpret_cast<API::FStructProperty*>(p)->get_struct();
    return st?st->get_fname()->to_string():L"?";
}
void describe_impl(std::string* out) {
    auto& api=API::get();
    std::wostringstream d;
    auto pawn=api->get_local_pawn(0);
    d<<L"pawn="<<(pawn?pawn->get_class()->get_fname()->to_string():L"none");
    auto cls=api->find_uobject<API::UClass>(L"Class /Script/Griffin.VehiclePawn");
    d<<L" vehiclePawnClass="<<(cls?L"found":L"missing");
    if(pawn&&cls)d<<L" pawnIsVehicle="<<(pawn->is_a(cls)?1:0);
    if(g_link.owner>=0)d<<L" linkedVia="<<(g_link.owner?L"controller":L"pawn")<<L"+"<<g_link.offset;
    Stage st{};Object* vehicle=cls?find_vehicle(cls,st):nullptr;
    if(vehicle) {
        auto p=vehicle->get_class()->find_property(L"VehicleState");
        d<<L" VehicleState="<<kind(p);
        if(kind(p)==L"StructProperty")d<<L"("<<struct_name(p)<<L")";
        Source state{};
        if(resolve_state(vehicle,state,st)) {
            if(state.object)d<<L" stateClass="<<state.object->get_class()->get_fname()->to_string();
            for(auto name:kValidNames)if(auto f=prop(state,name))d<<L" "<<name<<L"="<<kind(f)<<L":"<<flag(state,name);
            for(auto name:{L"Velocity",L"AngularVelocity",L"VehicleTransform"}) {
                auto f=prop(state,name);
                d<<L" "<<name<<L"="<<kind(f);
                if(kind(f)==L"StructProperty")d<<L"("<<struct_name(f)<<L","<<struct_size(f)<<L"B)";
            }
            for(auto name:{L"Throttle",L"SteeringInput",L"RPMScale"})d<<L" "<<name<<L"="<<kind(prop(state,name));
        }
    }
    *out=narrow(d.str());
}
bool describe(std::string* out) {
    __try {describe_impl(out);return true;}
    __except(EXCEPTION_EXECUTE_HANDLER) {*out="(describe faulted)";return false;}
}
std::string json_escape(const std::string& s) {
    std::string r;r.reserve(s.size()+8);
    for(char c:s){if(c=='"'||c=='\\'){r+='\\';r+=c;}else if(static_cast<unsigned char>(c)<0x20)r+=' ';else r+=c;}
    return r;
}
struct Feed {
    bool enabled{true};std::string ip{"127.0.0.1"};int port{},hz{};
    SOCKET socket{INVALID_SOCKET};sockaddr_in address{};double nextDue{};uint64_t sent{},errors{};
    void open() {
        if(!enabled)return;
        address.sin_family=AF_INET;address.sin_port=htons(static_cast<u_short>(port));
        if(inet_pton(AF_INET,ip.c_str(),&address.sin_addr)!=1){enabled=false;API::get()->log_error("[GR Motion] Invalid IPv4 destination: %s",ip.c_str());return;}
        socket=::socket(AF_INET,SOCK_DGRAM,IPPROTO_UDP);
        if(socket==INVALID_SOCKET){enabled=false;API::get()->log_error("[GR Motion] UDP socket failed: %d",WSAGetLastError());return;}
        u_long nonblocking=1;ioctlsocket(socket,FIONBIO,&nonblocking);
    }
    void send(const std::string& payload,uint64_t now) {
        if(!enabled||socket==INVALID_SOCKET||static_cast<double>(now)<nextDue)return;
        if(nextDue==0)nextDue=static_cast<double>(now);
        nextDue=std::max(nextDue+1000.0/hz,static_cast<double>(now));
        if(sendto(socket,payload.data(),static_cast<int>(payload.size()),0,reinterpret_cast<sockaddr*>(&address),sizeof(address))==SOCKET_ERROR) ++errors;
        else ++sent;
    }
    void close(){if(socket!=INVALID_SOCKET)closesocket(socket);socket=INVALID_SOCKET;}
};
std::map<std::string,std::string> config_read(const std::filesystem::path& path) {
    std::ifstream input(path);std::map<std::string,std::string> values;std::string line;
    auto trim=[](std::string s){auto a=s.find_first_not_of(" \t\r\n");auto b=s.find_last_not_of(" \t\r\n");return a==s.npos?std::string{}:s.substr(a,b-a+1);};
    while(std::getline(input,line)) {
        line=line.substr(0,line.find('#'));auto n=line.find('=');
        if(n!=line.npos)values[trim(line.substr(0,n))]=trim(line.substr(n+1));
    }return values;
}
double setting(const std::map<std::string,std::string>& v,const char* key,double fallback,double min,double max) {
    auto i=v.find(key);if(i==v.end())return fallback;
    try {size_t used{};double n=std::stod(i->second,&used);if(used!=i->second.size()||!std::isfinite(n)||n<min||n>max)throw 0;return n;}
    catch(...){API::get()->log_warn("[GR Motion] Invalid config %s; using default",key);return fallback;}
}
class GalacticRacerMotion final:public uevr::Plugin {
    std::filesystem::path profile;
    gr::Settings settings;gr::Sampler sampler;
    Feed hub{true,"127.0.0.1",20777,60},tools{true,"127.0.0.1",4123,100},external{true,"127.0.0.1",20778,120};
    std::atomic_bool enabled{true};bool sharedEnabled{true};
    HANDLE mapping{};gr::SharedMemory* shared{};
    std::mutex mutex;gr::Frame latest{};
    uint64_t tickTime{},lastStatus{};std::atomic_bool stop{false};
    uint64_t emitterId{},sessionId{};double sessionSeconds{};
    std::thread worker;
    std::atomic_bool initialized{false};
    std::atomic<uint64_t> samples{},validSamples{};
    // Diagnostics (written on the game thread, read by the sender thread under `mutex`).
    std::atomic<uint64_t> stageCounts[static_cast<int>(Stage::Count)]{};
    std::atomic<Stage> lastStage{Stage::Ok};bool haveStage{};uint64_t lastDescribe{};
    std::string detail;
    void note_stage(Stage stage) {
        ++stageCounts[static_cast<int>(stage)];
        auto now=GetTickCount64();
        if(haveStage&&stage==lastStage&&now-lastDescribe<5000)return;
        bool changed=!haveStage||stage!=lastStage;
        haveStage=true;lastStage=stage;lastDescribe=now;
        std::string d;describe(&d);
        if(changed)API::get()->log_info("[GR Motion] sample stage: %s | %s",stage_name(stage),d.c_str());
        std::scoped_lock lock(mutex);detail=std::move(d);
    }
    void status(const gr::Frame& f) {
        // Write status once per second; disk I/O runs only on the sender thread.
        std::ofstream out(profile/L"galactic_racer_motion_status.json");
        out<<"{\"samples\":"<<samples.load()<<",\"validSamples\":"<<validSamples.load()
           <<",\"simHubPackets\":"<<hub.sent<<",\"simToolsPackets\":"<<tools.sent
           <<",\"simHubExternalPackets\":"<<external.sent
           <<",\"udpErrors\":"<<hub.errors+tools.errors+external.errors<<",\"sharedMemory\":"<<(shared?"true":"false")
           <<",\"pluginVersion\":\"1.0.1-diag\"";
        {std::scoped_lock lock(mutex);
            out<<",\"stage\":\""<<stage_name(lastStage.load())<<"\",\"detail\":\""<<json_escape(detail)<<"\"";}
        out<<",\"stageCounts\":{";
        for(int i=0;i<static_cast<int>(Stage::Count);++i)
            out<<(i?",":"")<<"\""<<stage_name(static_cast<Stage>(i))<<"\":"<<stageCounts[i].load();
        out<<"},\"control\":{\"inputMode\":"<<g_mode.load()<<",\"inputSource\":"<<g_source.load()
           <<",\"locallyControlled\":"<<g_local.load()<<"}";
        out<<",\"frame\":"<<gr::json(f)<<"}";
    }
    void publish(gr::Frame f,uint64_t now,uint64_t session,double seconds) {
        f.TimestampMS=static_cast<uint32_t>(now);
        if(shared) {
            InterlockedIncrement(reinterpret_cast<volatile LONG*>(&shared->WriteSequence));
            MemoryBarrier();std::memcpy(&shared->Data,&f,sizeof(f));MemoryBarrier();
            InterlockedIncrement(reinterpret_cast<volatile LONG*>(&shared->WriteSequence));
        }
        if(hub.enabled)hub.send(gr::json(f),now);
        if(tools.enabled)tools.send(gr::simtools(f),now);
        if(external.enabled) {
            auto packet=gr::external_packet(f,emitterId,session,external.sent+1,seconds);
            external.send(std::string(reinterpret_cast<const char*>(&packet),sizeof(packet)),now);
        }
        if(now-lastStatus>=1000){status(f);lastStatus=now;}
    }
    void run() {
        uint32_t lastSequence{};uint64_t lastNeutral{};
        while(!stop) {
            uint64_t now=GetTickCount64(),tick{},session{};double seconds{};gr::Frame f{};
            {std::scoped_lock lock(mutex);f=latest;tick=tickTime;session=sessionId;seconds=sessionSeconds;}
            bool stale=!tick||now-tick>250;
            if(stale)f=gr::neutral(f,true);
            // Emit once per real physics sample. Never invent higher-rate frames.
            // On a frozen game thread, keep an explicitly inactive heartbeat.
            if((f.Sequence!=lastSequence)||((stale||!f.OutputActive)&&now-lastNeutral>=50)) {
                publish(f,now,session,seconds);lastSequence=f.Sequence;if(!f.OutputActive)lastNeutral=now;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
public:
    void stop_live() {
        enabled=false;stop=true;if(worker.joinable())worker.join();hub.close();tools.close();external.close();
        if(shared)UnmapViewOfFile(shared);if(mapping)CloseHandle(mapping);shared=nullptr;mapping=nullptr;
    }
    ~GalacticRacerMotion() override {stop_live();}
    void on_initialize() override {
        if(initialized.exchange(true))return;
        auto getDir=API::get()->param()->functions->get_persistent_dir;
        int n=getDir(nullptr,0);std::vector<wchar_t> buf(static_cast<size_t>(n)+2);getDir(buf.data(),static_cast<uint32_t>(buf.size()));profile=buf.data();
        auto cfg=config_read(profile/L"galactic_racer_motion.cfg");
        enabled=setting(cfg,"Enable",1,0,1)!=0;sharedEnabled=setting(cfg,"SharedMemoryEnable",1,0,1)!=0;
        auto feed=[&](Feed& f,const std::string& prefix){
            f.enabled=setting(cfg,(prefix+"Enable").c_str(),1,0,1)!=0;
            f.port=static_cast<int>(setting(cfg,(prefix+"Port").c_str(),f.port,1,65535));
            f.hz=static_cast<int>(setting(cfg,(prefix+"RateHz").c_str(),f.hz,1,240));
            if(cfg.contains(prefix+"Ip"))f.ip=cfg.at(prefix+"Ip");};
        feed(hub,"SimHub");feed(tools,"SimTools");feed(external,"SimHubExternal");
        settings.smoothingHz=setting(cfg,"AccelerationSmoothingHz",20,0,120);
        settings.maxAccelerationG=setting(cfg,"MaxAccelerationG",10,0.1,100);
        settings.maxAngularSpeedDeg=setting(cfg,"MaxAngularSpeedDeg",720,1,3600);
        settings.teleportDistanceM=setting(cfg,"TeleportDistanceM",10,1,1000);
        settings.maxDeltaSeconds=setting(cfg,"MaxDeltaSeconds",0.1,0.01,0.25);
        auto sign=[&](const char* name){double v=setting(cfg,name,1,-1,1);return v<0?-1.0:1.0;};
        settings.rollSign=sign("RollSign");settings.pitchSign=sign("PitchSign");settings.yawSign=sign("YawSign");
        settings.lateralSign=sign("LateralSign");settings.verticalSign=sign("VerticalSign");settings.longitudinalSign=sign("LongitudinalSign");
        latest.StructSize=sizeof(latest);
        if(!enabled){API::get()->log_info("[GR Motion] Disabled in configuration");return;}
        WSADATA wsa{};
        if(WSAStartup(MAKEWORD(2,2),&wsa)==0){hub.open();tools.open();external.open();}
        else {hub.enabled=false;tools.enabled=false;external.enabled=false;API::get()->log_error("[GR Motion] WSAStartup failed");}
        if(sharedEnabled) {
            mapping=CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(gr::SharedMemory),L"Local\\GalacticRacerTelemetryV1");
            if(mapping)shared=static_cast<gr::SharedMemory*>(MapViewOfFile(mapping,FILE_MAP_ALL_ACCESS,0,0,sizeof(gr::SharedMemory)));
            if(!shared)API::get()->log_error("[GR Motion] Shared memory unavailable: %lu",GetLastError());
        }
        emitterId=(GetTickCount64()<<32)^GetCurrentProcessId();sessionId=emitterId;
        worker=std::thread([this]{run();});
        API::get()->log_info("[GR Motion] v1.0.1-diag initialized; SimHub=%s:%d SimTools=%s:%d shared=%d",hub.ip.c_str(),hub.port,tools.ip.c_str(),tools.port,shared!=nullptr);
    }
    void on_post_engine_tick(API::UGameEngine*,float dt) override {
        if(!enabled||!initialized)return;
        gr::Sample s{};
        Stage stage{Stage::Ok};
        if(!sample_guarded(&s,dt,&stage))s={};
        note_stage(stage);
        s.timestampMs=GetTickCount64();++samples;if(s.valid)++validSamples;
        auto f=sampler.update(s,settings);
        {std::scoped_lock lock(mutex);
            if(s.identity&&sessionId!=(emitterId^s.identity)){sessionId=emitterId^s.identity;sessionSeconds=0;}
            if(s.valid&&!s.paused&&std::isfinite(dt)&&dt>0)sessionSeconds+=dt;
            latest=f;tickTime=s.timestampMs;
        }
    }
};
// Lifetime is the game process. UEVR has no safe callback removal for DLL unload.
auto plugin=std::make_unique<GalacticRacerMotion>();
}
// Allows the supplied dev helper to initialize this exact plugin in an already
// injected game without restarting the user's race. No standalone injection of UEVR.
extern "C" __declspec(dllexport) DWORD WINAPI SWGR_InitializeLive(void*) {
    auto backend=GetModuleHandleW(L"UEVRBackend.dll");
    auto param=backend?reinterpret_cast<UEVR_PluginInitializeParam*>(GetProcAddress(backend,"g_plugin_initialize_param")):nullptr;
    if(!param)return 1;
    return uevr_plugin_initialize(param)?0:2;
}
extern "C" __declspec(dllexport) DWORD WINAPI SWGR_StopLive(void*) {
    plugin->stop_live();return 0;
}
