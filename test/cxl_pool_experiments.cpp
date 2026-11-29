// Single-host experiments using the production MVVM CXL stream and memory adapter.
// Native vector work below is a controlled memory-access kernel, not an AOT application.
#include "wamr_cxl_stream.h"
#include "wamr_memory_instance.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sched.h>
#include <stdexcept>
#include <string>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

using Clock = std::chrono::steady_clock;
static double ms(Clock::duration d) { return std::chrono::duration<double,std::milli>(d).count(); }
static std::uint64_t ns() { return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count(); }
static void pin(int cpu) {
    if (cpu < 0 || cpu >= CPU_SETSIZE) throw std::invalid_argument("invalid CPU");
    cpu_set_t mask; CPU_ZERO(&mask); CPU_SET(cpu,&mask);
    if (sched_setaffinity(0,sizeof(mask),&mask)) throw std::runtime_error("affinity failed");
}
static void put(int fd,const void *p,std::size_t n) {
    auto *b=static_cast<const char*>(p);
    while(n) { auto r=write(fd,b,n); if(r<=0) throw std::runtime_error("pipe write failed"); b+=r;n-=r; }
}
static void get(int fd,void *p,std::size_t n) {
    auto *b=static_cast<char*>(p);
    while(n) { auto r=read(fd,b,n); if(r<=0) throw std::runtime_error("pipe read failed"); b+=r;n-=r; }
}
class CopyReader final:public ::ReadStream {
    mvvm::cxl::ReadStream &reader;
    std::unique_ptr<char[]> allocation;
    char *preallocated;
    std::size_t capacity;
public:
    CopyReader(mvvm::cxl::ReadStream &r,char *p,std::size_t n):reader(r),preallocated(p),capacity(n){}
    bool read(char *p,std::size_t n)const override{return reader.read(p,n);}
    bool ignore(std::size_t n)const override{return reader.ignore(n);}
    std::size_t tellg()const override{return reader.tellg();}
    const char *read_view(std::size_t n)override{
        if(n>capacity) return nullptr;
        char *p=preallocated;
        if(!p){allocation.reset(new char[n]);p=allocation.get();}
        return reader.read(p,n)?p:nullptr;
    }
};
struct Result {
    double restore_ms,touch_ms,kernel_ms;
    std::uint64_t touch_end,work_end;
    long minor_faults;
    std::uint64_t checksum;
};
__attribute__((noinline)) static void triad(float *a,const float*b,const float*c,std::size_t n) {
    for(std::size_t i=0;i<n;++i) a[i]=b[i]+3.0f*c[i];
    asm volatile("" ::: "memory");
}
int main(int argc,char**argv) {
 try {
    int node=1,producer=2,consumer=4,cycles=10,touch=100,passes=0;
    std::size_t mib=64; std::string mode="view";
    for(int i=1;i<argc;++i) {
        std::string arg=argv[i];
        if(i+1>=argc)throw std::invalid_argument("missing argument value");
        std::string value=argv[++i];
        if(arg=="--node")node=std::stoi(value);
        else if(arg=="--mib")mib=std::stoull(value);
        else if(arg=="--cycles")cycles=std::stoi(value);
        else if(arg=="--touch")touch=std::stoi(value);
        else if(arg=="--passes")passes=std::stoi(value);
        else if(arg=="--mode")mode=value;
        else if(arg=="--producer")producer=std::stoi(value);
        else if(arg=="--consumer")consumer=std::stoi(value);
        else throw std::invalid_argument("unknown argument");
    }
    if((mode!="view"&&mode!="copy"&&mode!="precopy")||mib<1||mib>1024||cycles<1||touch<0||touch>100||passes<0)
        throw std::invalid_argument("invalid configuration");
    pin(producer);
    std::size_t bytes=mib*1024*1024;
    auto setup_start=Clock::now();
    auto region=mvvm::cxl::SharedRegion::createNumaForkRegion(bytes+65536,node,true);
    double region_ms=ms(Clock::now()-setup_start);
    std::vector<uint8_t> source_bytes(bytes,0);
    std::size_t n=(bytes-64)/(3*sizeof(float));
    auto *fa=reinterpret_cast<float*>(source_bytes.data()+64);
    std::fill_n(fa,n,1.f);std::fill_n(fa+n,n,2.f);std::fill_n(fa+2*n,n,3.f);
    WASMMemoryInstance source{};source.module_type=1;source.num_bytes_per_page=65536;
    source.cur_page_count=source.max_page_count=bytes/65536;
    source.memory_data=source_bytes.data();source.memory_data_size=bytes;source.memory_data_end=source.memory_data+bytes;
    source.heap_data=source.memory_data+65536;source.heap_data_end=source.heap_data+131072;
    WAMRMemoryInstance checkpoint{};checkpoint.dump_impl(&source);
    int request[2],response[2];if(pipe(request)||pipe(response))throw std::runtime_error("pipe failed");
    pid_t child=fork();if(child<0)throw std::runtime_error("fork failed");
    if(child==0) {
        close(request[1]);close(response[0]);pin(consumer);
        std::unique_ptr<char[]> pre;
        auto private_start=Clock::now();
        if(mode=="precopy") {pre.reset(new char[bytes]);std::memset(pre.get(),0,bytes);asm volatile("" ::: "memory");}
        double private_ms=ms(Clock::now()-private_start);put(response[1],&private_ms,sizeof(private_ms));
        for(int cycle=0;cycle<=cycles;++cycle) {
            int command;get(request[0],&command,sizeof(command));if(command!=cycle)throw std::runtime_error("generation mismatch");
            mvvm::cxl::ReadStream reader(region);
            if(!reader.waitUntilReady(std::chrono::seconds(10)))throw std::runtime_error("not published");
            struct rusage before{},after{};getrusage(RUSAGE_SELF,&before);
            auto begin=Clock::now();CopyReader copied(reader,pre.get(),bytes);
            auto decoded=mode=="view"?struct_pack::deserialize<WAMRMemoryInstance>(reader):struct_pack::deserialize<WAMRMemoryInstance>(copied);
            if(!decoded)throw std::runtime_error("decode failed");
            WASMMemoryInstance restored{};decoded.value().restore_impl(&restored);
            if(region->contains(restored.memory_data,bytes)!=(mode=="view"))throw std::runtime_error("unexpected mapping");
            if(restored.heap_data!=restored.memory_data+65536||restored.heap_data_end!=restored.heap_data+131072)
                throw std::runtime_error("heap alias mismatch");
            auto restored_at=Clock::now();
            std::uint64_t checksum=0;std::size_t pages=(bytes/4096)*touch/100;
            for(std::size_t p=0;p<pages;++p)checksum+=static_cast<volatile uint8_t*>(restored.memory_data)[p*4096];
            auto touch_at=Clock::now();auto touch_ns=ns();
            auto *a=reinterpret_cast<float*>(restored.memory_data+64);
            if(reinterpret_cast<std::uintptr_t>(a)%alignof(float))throw std::runtime_error("unaligned float view");
            for(int pass=0;pass<passes;++pass)triad(a,a+n,a+2*n,n);
            auto work_at=Clock::now();auto work_ns=ns();getrusage(RUSAGE_SELF,&after);
            std::uint64_t epoch;std::memcpy(&epoch,restored.memory_data,sizeof(epoch));
            if(epoch!=static_cast<std::uint64_t>(cycle))throw std::runtime_error("stale image");
            // Full image comparison precedes mutation when there is no kernel.
            std::memcpy(source_bytes.data(),&epoch,sizeof(epoch));
            if(!passes&&std::memcmp(restored.memory_data,source_bytes.data(),bytes))throw std::runtime_error("byte mismatch");
            if(passes)for(std::size_t i=0;i<n;++i)
                if(a[i]!=11.f||a[n+i]!=2.f||a[2*n+i]!=3.f)throw std::runtime_error("triad verifier failed");
            mvvm::cxl::ReadStream placement(region);auto shared=struct_pack::deserialize<WAMRMemoryInstance>(placement);
            if(!shared)throw std::runtime_error("placement decode failed");
            for(int s=0;s<32;++s){auto *p=shared.value().memory_data.data()+s*(bytes/32);volatile uint8_t v=*p;(void)v;
                if(region->pageNumaNode(p)!=node)throw std::runtime_error("incorrect placement");}
            restored.memory_data[32]=0xa5;
            Result r{ms(restored_at-begin),ms(touch_at-restored_at),ms(work_at-touch_at),touch_ns,work_ns,
                     after.ru_minflt-before.ru_minflt,checksum};
            put(response[1],&r,sizeof(r));
        }
        _exit(0);
    }
    close(request[0]);close(response[1]);double private_ms;get(response[0],&private_ms,sizeof(private_ms));
    // An external harness can release several fully prepared workers together.
    if(const char *gate=getenv("MVVM_EXPERIMENT_GATE_FD")){char go;get(std::stoi(gate),&go,1);}
    std::cout<<"cycle,warmup,node,mode,mib,touch_percent,passes,region_setup_ms,private_setup_ms,serialize_ms,commit_ms,restore_ms,touch_ms,kernel_ms,handoff_ms,application_ms,minor_faults,checksum\n"<<std::setprecision(10);
    mvvm::cxl::WriteStream writer(region);
    for(int cycle=0;cycle<=cycles;++cycle) {
        std::uint64_t epoch=cycle;std::memcpy(source_bytes.data(),&epoch,sizeof(epoch));
        writer.reset();auto start=Clock::now();auto start_ns=ns();
        struct_pack::serialize_to(writer,checkpoint);auto serialized=Clock::now();
        if(!writer.commit())throw std::runtime_error("commit failed");auto committed=Clock::now();
        put(request[1],&cycle,sizeof(cycle));Result r{};get(response[0],&r,sizeof(r));
        mvvm::cxl::ReadStream own(region);auto image=struct_pack::deserialize<WAMRMemoryInstance>(own);
        if(!image||image.value().memory_data[32]!=(mode=="view"?0xa5:0))throw std::runtime_error("sharing invariant failed");
        std::cout<<cycle<<','<<(cycle==0)<<','<<node<<','<<mode<<','<<mib<<','<<touch<<','<<passes<<','<<region_ms<<','<<private_ms<<','
                 <<ms(serialized-start)<<','<<ms(committed-serialized)<<','<<r.restore_ms<<','<<r.touch_ms<<','<<r.kernel_ms<<','
                 <<(r.touch_end-start_ns)/1e6<<','<<(r.work_end-start_ns)/1e6<<','<<r.minor_faults<<','<<r.checksum<<'\n';
    }
    int status;if(waitpid(child,&status,0)!=child||!WIFEXITED(status)||WEXITSTATUS(status))throw std::runtime_error("consumer failed");
    std::cerr<<"PASS: "<<cycles<<" measured generations; full image/kernel, heap alias, placement, and sharing checks\n";
    return 0;
 }catch(const std::exception&e){std::cerr<<"FAIL: "<<e.what()<<'\n';return 1;}
}
