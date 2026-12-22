#include "audio.hpp"
#include "tag_link.hpp"
#include "tag.hpp"
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <chrono>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>
#include <fstream>
#include <cstring>

struct Packet { uint64_t qpc; uint32_t frames, flags; size_t offset; };
struct Received {
    uint64_t frames=0; float peak=0; std::string error;
    std::array<uint64_t,5> phaseFrames{};
    std::array<float,5> phasePeak{};
    std::atomic<bool> ready=false;
    std::vector<float> audio; std::vector<Packet> packets;
};
// Discard samples in smoke tests; retain them only for explicit --record-pair measurements.
static void receive(std::stop_token stop,const std::wstring& id,Received& result,std::atomic<bool>* record=nullptr,bool loopback=false,unsigned rate=mic::rate,WORD channels=2,std::atomic<unsigned>* phase=nullptr) {
    auto check=[](HRESULT hr,const char* where) { if(FAILED(hr)) throw std::runtime_error(where); };
    HRESULT init=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
    if(FAILED(init)) { result.error="Receiver COM initialization"; return; }
    {
        using Microsoft::WRL::ComPtr;
        ComPtr<IMMDeviceEnumerator> e; ComPtr<IMMDevice> d;
        ComPtr<IAudioClient> client; ComPtr<IAudioCaptureClient> capture;
        HANDLE event=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        bool started=false;
        try {
            if(record) { result.audio.reserve(mic::rate*16); result.packets.reserve(2000); }
            if(!event) throw std::runtime_error("Receiver event");
            check(CoCreateInstance(__uuidof(MMDeviceEnumerator),nullptr,CLSCTX_ALL,IID_PPV_ARGS(&e)),"Receiver enumerator");
            check(e->GetDevice(id.c_str(),&d),"Receiver endpoint");
            check(d->Activate(__uuidof(IAudioClient),CLSCTX_ALL,nullptr,reinterpret_cast<void**>(client.GetAddressOf())),"Receiver activation");
            const WORD align=static_cast<WORD>(channels*sizeof(float));
            WAVEFORMATEX format{WAVE_FORMAT_IEEE_FLOAT,channels,rate,rate*align,align,32,0};
            check(client->Initialize(AUDCLNT_SHAREMODE_SHARED,AUDCLNT_STREAMFLAGS_EVENTCALLBACK|AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM|AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY|(loopback?AUDCLNT_STREAMFLAGS_LOOPBACK:0),200000,0,&format,nullptr),"Receiver initialization");
            check(client->SetEventHandle(event),"Receiver set event"); check(client->GetService(IID_PPV_ARGS(&capture)),"Receiver capture service");
            check(client->Start(),"Receiver start"); started=true;
            result.ready=true;
            while(!stop.stop_requested()) {
                WaitForSingleObject(event,100);
                UINT32 n=0; check(capture->GetNextPacketSize(&n),"Receiver packet size");
                while(n) {
                    BYTE* bytes=nullptr; DWORD flags=0; UINT64 qpc=0;
                    check(capture->GetBuffer(&bytes,&n,&flags,nullptr,&qpc),"Receiver buffer");
                    result.frames+=n;
                    const auto stage=phase?std::min(phase->load(),4u):0u;
                    result.phaseFrames[stage]+=n;
                    if(record && record->load() && result.audio.size()+n<=mic::rate*16) {
                        result.packets.push_back({qpc,n,flags,result.audio.size()});
                        const auto samples=reinterpret_cast<const float*>(bytes);
                        for(unsigned i=0;i<n;++i) {
                            float value=0;
                            if(!(flags&AUDCLNT_BUFFERFLAGS_SILENT)) for(unsigned ch=0;ch<channels;++ch) value+=samples[i*channels+ch]/channels;
                            result.audio.push_back(value);
                        }
                    }
                    if(!(flags&AUDCLNT_BUFFERFLAGS_SILENT)) {
                        auto samples=reinterpret_cast<float*>(bytes);
                        for(unsigned i=0;i<n*channels;++i) { if(!std::isfinite(samples[i])) result.error="Non-finite received audio"; else {result.peak=std::max(result.peak,std::abs(samples[i]));result.phasePeak[stage]=std::max(result.phasePeak[stage],std::abs(samples[i]));} }
                    }
                    check(capture->ReleaseBuffer(n),"Receiver release"); check(capture->GetNextPacketSize(&n),"Receiver next packet");
                }
            }
        } catch(const std::exception& ex) { result.error=ex.what(); }
        if(started) client->Stop(); if(event) CloseHandle(event);
    }
    CoUninitialize();
}

static void require(bool v,const char* message) { if(!v) throw std::runtime_error(message); }
static void saveRecording(const std::filesystem::path& path,const Received& r) {
    require(r.error.empty(),r.error.c_str()); require(!r.packets.empty(),"No recorded packets");
    std::ofstream f(path,std::ios::binary); f.exceptions(std::ios::failbit|std::ios::badbit);
    for(const auto& p:r.packets) {
        f.write(reinterpret_cast<const char*>(&p.qpc),8);
        f.write(reinterpret_cast<const char*>(&p.frames),4);
        f.write(reinterpret_cast<const char*>(&p.flags),4);
        f.write(reinterpret_cast<const char*>(r.audio.data()+p.offset),p.frames*4);
    }
}
static void probeCable(const mic::Device& output,const mic::Device& input,const std::filesystem::path& folder) {
    require(output.name==L"CABLE Input (VB-Audio Virtual Cable)" && input.name==L"CABLE Output (VB-Audio Virtual Cable)","Probe requires the VB-CABLE pair");
    require(!std::filesystem::exists(folder),"Use a new probe directory");
    std::filesystem::create_directories(folder);
    auto check=[](HRESULT hr,const char* message){require(SUCCEEDED(hr),message);};
    check(CoInitializeEx(nullptr,COINIT_MULTITHREADED),"Probe COM");
    struct ComEnd { ~ComEnd(){CoUninitialize();} } comEnd;
    using Microsoft::WRL::ComPtr;
    ComPtr<IMMDeviceEnumerator> e; ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> client; ComPtr<IAudioRenderClient> render;
    check(CoCreateInstance(__uuidof(MMDeviceEnumerator),nullptr,CLSCTX_ALL,IID_PPV_ARGS(&e)),"Probe enumerator");
    check(e->GetDevice(output.id.c_str(),&device),"Probe endpoint");
    check(device->Activate(__uuidof(IAudioClient),CLSCTX_ALL,nullptr,reinterpret_cast<void**>(client.GetAddressOf())),"Probe activate");
    WAVEFORMATEX format{WAVE_FORMAT_IEEE_FLOAT,2,mic::rate,mic::rate*8,8,32,0};
    check(client->Initialize(AUDCLNT_SHAREMODE_SHARED,AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM|AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,200000,0,&format,nullptr),"Probe initialize");
    check(client->GetService(IID_PPV_ARGS(&render)),"Probe render");
    UINT32 capacity=0; check(client->GetBufferSize(&capacity),"Probe capacity");
    Received sent,received; sent.audio.reserve(mic::rate*14); sent.packets.reserve(4000);
    std::atomic<bool> record=false;
    std::jthread receiver([&](std::stop_token s){receive(s,input.id,received,&record);});
    for(int i=0;i<100 && !received.ready;++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    require(received.ready,"Probe receiver start");
    BYTE* bytes=nullptr; check(render->GetBuffer(capacity,&bytes),"Probe prime");
    check(render->ReleaseBuffer(capacity,AUDCLNT_BUFFERFLAGS_SILENT),"Probe release prime");
    check(client->Start(),"Probe start");
    struct Stop { IAudioClient* p; ~Stop(){p->Stop();} } stop{client.Get()};
    LARGE_INTEGER frequency; QueryPerformanceFrequency(&frequency);
    uint32_t rng=0x1729abcd; auto start=std::chrono::steady_clock::now();
    unsigned minPadding=UINT_MAX,maxPadding=0;
    for(;;) {
        double seconds=std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();
        if(seconds>=11) break;
        if(seconds>=1) record=true;
        UINT32 padding=0; check(client->GetCurrentPadding(&padding),"Probe padding");
        const auto n=capacity-padding;
        if(n) {
            check(render->GetBuffer(n,&bytes),"Probe buffer"); auto samples=reinterpret_cast<float*>(bytes);
            LARGE_INTEGER qpc; QueryPerformanceCounter(&qpc);
            if(record) {
                sent.packets.push_back({static_cast<uint64_t>(static_cast<long double>(qpc.QuadPart)*10000000/frequency.QuadPart),n,0,sent.audio.size()});
                minPadding=std::min(minPadding,padding); maxPadding=std::max(maxPadding,padding);
            }
            for(unsigned i=0;i<n;++i) {
                rng=rng*1664525u+1013904223u;
                float value=seconds>=1 && seconds<9 ? (static_cast<float>(rng>>8)/8388608.0f-1.0f)*0.02f:0.0f;
                samples[i*2]=value; samples[i*2+1]=value;
                if(record) sent.audio.push_back(value);
            }
            check(render->ReleaseBuffer(n,0),"Probe release");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    record=false; receiver.request_stop(); receiver.join();
    saveRecording(folder/L"raw.pcmq",sent); saveRecording(folder/L"processed.pcmq",received);
    std::ofstream(folder/L"endpoints.txt")<<"raw: synthetic samples at render submission QPC (not playback timestamp)\nprocessed: CABLE Output capture\n";
    std::ofstream report(folder/L"probe.txt");
    report<<"render_capacity_frames="<<capacity<<" padding_min="<<minPadding<<" padding_max="<<maxPadding<<"\n";
    std::cout<<"PROBE SAVED; render capacity="<<capacity<<" queued frames="<<minPadding<<".."<<maxPadding<<"\n";
}
// Missing model inputs must neither jump forward to live speech nor replay its delayed history.
static void denoisePlayoutTest() {
    struct DelayedFx {
        std::vector<float> history;size_t position=0;
        explicit DelayedFx(unsigned delay):history(delay) {}
        void strength(float) {}
        void reset() {std::fill(history.begin(),history.end(),0.0f);position=0;}
        void process(const float* in,float* out) {
            for(unsigned i=0;i<mic::block;++i) {
                out[i]=history[position];history[position]=in[i];position=(position+1)%history.size();
            }
        }
    };
    for(unsigned delay:{1440u,3360u}) {
        DelayedFx fx(delay);
        require(mic::measureDenoiseDelay(fx,1)==delay,"Probe finds CPU/NVIDIA-sized delay");
        fx.reset();mic::DenoisePlayout playout(delay);
        std::array<float,mic::block> in{},out{};
        unsigned unaligned=0;
        for(unsigned frame=0;frame<90;++frame) {
            for(unsigned i=0;i<mic::block;++i) in[i]=0.1f+(frame*mic::block+i)*0.00001f;
            const bool processed=!(frame>=18 && frame<=22) && frame!=55;
            if(processed) fx.process(in.data(),out.data());else out=in;
            const unsigned index=(frame+1)*mic::block-1;
            const float expected=index<delay?0:0.1f+(index-delay)*0.00001f;
            if(std::abs(out.back()-expected)>0.001f) ++unaligned;
            playout.process(in.data(),out.data(),processed);
            // Past the 5 ms transition, every sample must retain its original capture time.
            for(unsigned i=mic::block/2;i<mic::block;++i) {
                const unsigned sample=frame*mic::block+i;
                const float want=sample<delay?0:0.1f+(sample-delay)*0.00001f;
                require(std::abs(out[i]-want)<0.000001f,"Denoiser fallback/recovery moved speech in time");
            }
        }
        require(unaligned>6,"Regression exercises raw jumps and stale delayed model output");
        // A late result (input consumed, output discarded) costs one dry block, not a warm-up.
        for(unsigned frame=90;frame<92;++frame) {
            for(unsigned i=0;i<mic::block;++i) in[i]=0.1f+(frame*mic::block+i)*0.00001f;
            fx.process(in.data(),out.data());
            const bool late=frame==90;
            if(late) out=in;
            playout.process(in.data(),out.data(),!late,false,true);
            if(!late) for(unsigned i=mic::block/2;i<mic::block;++i)
                require(std::abs(out[i]-(0.1f+(frame*mic::block+i-delay)*0.00001f))<0.000001f,"A consumed late block must not restart the warm-up");
        }
        // Reset after speech must drain both histories, not leak the pre-reset voice.
        fx.reset();in.fill(0);
        for(unsigned frame=0;frame<10;++frame) {
            fx.process(in.data(),out.data());playout.process(in.data(),out.data(),true,frame==0);
            for(unsigned i=mic::block/2;i<mic::block;++i) require(out[i]==0,"Reset replayed old dry speech");
        }
    }
    mic::DenoisePlayout transition(0);
    std::array<float,mic::block> in{},out{};in.fill(0.8f);out.fill(0.2f);
    transition.process(in.data(),out.data(),true);
    transition.process(in.data(),out.data(),false);
    require(std::abs(out.front()-0.2f)<0.003f && out.back()==0.8f,"Fallback boundary is smoothed without a persistent gain change");
    out.fill(0.2f);transition.process(in.data(),out.data(),true);
    require(std::abs(out.front()-0.8f)<0.003f && out.back()==0.2f,"Denoiser recovery boundary is smoothed");
}

static void denoiseWorkerTest() {
    struct SlowFx {
        std::atomic<int> delayMs{0};std::atomic<int> resets{0};
        void process(const float* in,float* out,std::stop_token){std::this_thread::sleep_for(std::chrono::milliseconds(delayMs.load()));for(unsigned i=0;i<mic::block;++i)out[i]=in[i]*0.5f;}
        void reset(std::stop_token){++resets;}
        void strength(float,std::stop_token){}
    } fx;
    mic::Stats stats;
    std::array<float,mic::block> in{},out{};in.fill(0.8f);
    using Clock=std::chrono::steady_clock;using std::chrono::milliseconds;
    mic::DenoiseWorker<SlowFx> worker(fx,stats,1);
    require(worker.process(in.data(),out.data(),1,false,milliseconds(200)) && out[0]==0.4f,"Idle GPU worker denoises the block");
    require(worker.consumed(),"A denoised block was consumed");
    constexpr int stallMs=224;fx.delayMs=stallMs;
    auto begin=Clock::now();
    require(!worker.process(in.data(),out.data(),1,false,milliseconds(20)),"A stalled GPU run reports a late block");
    require(Clock::now()-begin<milliseconds(120),"A stalled GPU run held the DSP past its budget");
    require(worker.consumed(),"A late block was still consumed by the model");
    begin=Clock::now();
    require(!worker.process(in.data(),out.data(),1,true,milliseconds(20)) && Clock::now()-begin<milliseconds(15),"A busy GPU worker must not make the DSP wait");
    require(!worker.consumed(),"A busy worker skipped the block");
    std::this_thread::sleep_for(milliseconds(300));
    fx.delayMs=0;
    out.fill(0);
    require(worker.process(in.data(),out.data(),1,true,milliseconds(200)) && out[0]==0.4f,"GPU worker recovers after a stall");
    require(fx.resets.load()==1,"Resets requested while busy collapse into one, run on the worker");
    require(stats.maxRunMs>stallMs*0.9f,"Worker records the 224 ms synthetic stalled run");
    require(!worker.process(in.data(),out.data(),1,true,milliseconds(200),true),"Catch-up defers model work");
    require(!worker.consumed(),"Catch-up skips the block");
    require(worker.process(in.data(),out.data(),1,false,milliseconds(200)),"Worker processes after catch-up");
    require(fx.resets.load()==2,"Catch-up must retain a pending model reset");
    struct FailingFx {
        void process(const float*,float*,std::stop_token) {throw std::runtime_error("fake inference failure");}
        void reset(std::stop_token) {} void strength(float,std::stop_token) {}
    } failing;
    mic::DenoiseWorker<FailingFx> failed(failing,stats,1);
    bool threw=false;
    try {failed.process(in.data(),out.data(),1,false,milliseconds(200));}
    catch(const std::runtime_error&) {threw=true;}
    require(threw,"Inference errors must propagate on the waiting call");
}
static void stereoDenoiseWorkerTest() {
    using Clock=std::chrono::steady_clock;using std::chrono::milliseconds;
    constexpr unsigned delay=mic::block*2;
    struct DelayedStereo {
        std::array<float,delay*2> history{};unsigned position=0;
        std::atomic<bool> holdNext{false};
        std::atomic<unsigned> resets{0},strengthCalls{0};std::atomic<float> applied{1};
        std::mutex mutex;std::condition_variable changed;
        bool entered=false,released=false;Clock::time_point enteredAt{};
        void process(const float* in,float* out,std::stop_token) {
            if(holdNext.exchange(false)) {
                std::unique_lock lock(mutex);entered=true;enteredAt=Clock::now();changed.notify_all();
                if(!changed.wait_for(lock,milliseconds(2000),[&]{return released;}))throw std::runtime_error("Synthetic stereo stall was not released");
            }
            for(unsigned i=0;i<mic::block;++i) {
                out[i]=history[position];out[i+mic::block]=history[position+delay];
                history[position]=in[i];history[position+delay]=in[i+mic::block];position=(position+1)%delay;
            }
        }
        void reset(std::stop_token){history.fill(0);position=0;++resets;}
        void strength(float value,std::stop_token){applied=value;++strengthCalls;}
    } fx;
    mic::Stats stats;
    mic::DenoiseWorker<DelayedStereo,2> worker(fx,stats,1);
    mic::DenoisePlayout left(delay),right(delay);
    std::array<float,mic::block*2> in{},out{};
    unsigned generationFrame=0;Clock::duration waited{};std::array<float,2> raw{};
    auto marker=[](unsigned sample,unsigned channel){return channel?-.4f-sample*.000001f:.1f+sample*.000001f;};
    auto render=[&](unsigned frame,bool reset,bool skip,float strength,milliseconds budget,bool retryBusy=false) {
        for(unsigned i=0;i<mic::block;++i){in[i]=marker(frame*mic::block+i,0);in[i+mic::block]=marker(frame*mic::block+i,1);}
        out.fill(.95f);bool wet=false;
        for(unsigned attempt=0;;++attempt) {
            const auto begin=Clock::now();wet=worker.process(in.data(),out.data(),strength,reset,budget,skip);waited=Clock::now()-begin;
            if(wet || !retryBusy)break;
            require(waited<milliseconds(15) && attempt<1000,"Stereo recovery did not finish after the stall was released");
            std::this_thread::sleep_for(milliseconds(1));
        }
        raw={out[mic::block/2],out[mic::block+mic::block/2]};
        if(!wet){for(float sample:out)require(sample==.95f,"A late stereo job overwrote the caller's output");out=in;}
        if(reset)generationFrame=frame;
        left.process(in.data(),out.data(),wet,reset);right.process(in.data()+mic::block,out.data()+mic::block,wet,reset);
        for(unsigned channel=0;channel<2;++channel)for(unsigned i=mic::block/2;i<mic::block;++i) {
            const unsigned sample=frame*mic::block+i;
            const float expected=sample<generationFrame*mic::block+delay?0:marker(sample-delay,channel);
            require(std::isfinite(out[channel*mic::block+i]) && std::abs(out[channel*mic::block+i]-expected)<.000001f,"Stereo fallback/recovery moved a channel on the capture timeline");
        }
        return wet;
    };
    for(unsigned frame=0;frame<8;++frame)require(render(frame,false,false,1,milliseconds(200)),"Idle stereo worker missed a block");
    fx.holdNext=true;
    require(!render(8,false,false,1,milliseconds(20)),"A stalled stereo pair must fall back together");
    require(waited<milliseconds(120),"Stereo inference held DSP past one shared deadline");
    Clock::time_point stalledAt;
    {std::unique_lock lock(fx.mutex);require(fx.changed.wait_for(lock,milliseconds(1000),[&]{return fx.entered;}),"Stereo stall did not start");stalledAt=fx.enteredAt;}
    for(unsigned frame=9;frame<30;++frame) {
        require(!render(frame,frame==9,false,.75f,milliseconds(20)),"A busy stereo worker must keep both channels dry");
        require(waited<milliseconds(15),"A busy stereo worker waited again");
    }
    require(fx.resets==0 && fx.strengthCalls==0,"Busy stereo reconfiguration ran concurrently with inference");
    std::this_thread::sleep_until(stalledAt+milliseconds(224));
    {std::lock_guard lock(fx.mutex);fx.released=true;}fx.changed.notify_all();
    require(render(30,false,false,.75f,milliseconds(200),true),"Stereo worker did not recover");
    require(raw[0]==0 && raw[1]==0,"Stereo recovery returned the abandoned result or retained pre-reset audio");
    require(fx.resets==1 && fx.strengthCalls==1 && fx.applied==.75f,"Pending stereo reset/strength was not applied once to the next job");
    require(stats.maxRunMs>224*.9f,"Stereo worker did not record the 224 ms stall");
    for(unsigned frame=31;frame<36;++frame)require(render(frame,false,false,.75f,milliseconds(200)),"Stereo recovery lost a block");
    require(!render(36,true,true,.5f,milliseconds(200)),"Stereo catch-up submitted model work");
    require(render(37,false,false,.5f,milliseconds(200)),"Stereo worker did not resume after catch-up");
    require(fx.resets==2 && fx.strengthCalls==2 && fx.applied==.5f,"Stereo catch-up lost its pending reset/strength");
    for(unsigned frame=38;frame<42;++frame)require(render(frame,false,false,.5f,milliseconds(200)),"Stereo catch-up recovery lost a block");
    struct FailingStereo {
        void process(const float*,float* out,std::stop_token){out[mic::block]=.8f;throw std::runtime_error("fake stereo inference failure");}
        void reset(std::stop_token){}void strength(float,std::stop_token){}
    } failing;
    mic::DenoiseWorker<FailingStereo,2> failed(failing,stats,1);bool threw=false;const auto beforeFailure=out;
    try{failed.process(in.data(),out.data(),1,false,milliseconds(200));}catch(const std::runtime_error&){threw=true;}
    require(threw && out==beforeFailure,"Stereo inference failure must propagate without publishing a partial pair");
    std::cout<<"PASS: paired stereo deadline, 224 ms stall, late-result discard, pending reset/strength and aligned recovery\n";
}
namespace mic {
void checkDenoiseCancellation() {
    using Clock=std::chrono::steady_clock;using std::chrono::milliseconds;
    enum class Phase {Run,Reset,Strength};
    auto check=[]<unsigned Channels>(Phase phase) {
        struct Gate {
            std::mutex mutex;std::condition_variable changed;
            bool entered=false,returned=false,released=false,timedOut=false;
            void hold() {
                std::unique_lock lock(mutex);entered=true;changed.notify_all();
                timedOut=!changed.wait_for(lock,milliseconds(2000),[&]{return released;});returned=true;
            }
            void release(){{std::lock_guard lock(mutex);released=true;}changed.notify_all();}
        } gate;
        struct Fx {
            Gate& gate;Phase phase;unsigned runs=0,resets=0,strengths=0,runCalls=0,resetCalls=0,strengthCalls=0;
            void process(const float* in,float* out,std::stop_token stop) {
                ++runCalls;
                for(unsigned channel=0;channel<Channels;++channel) {
                    if(stop.stop_requested())return;
                    ++runs;if(phase==Phase::Run && channel==0)gate.hold();
                    std::copy_n(in+channel*block,block,out+channel*block);
                }
            }
            void reset(std::stop_token stop) {
                ++resetCalls;
                for(unsigned step=0;step<20*Channels;++step) {
                    if(stop.stop_requested())return;
                    ++resets;if(phase==Phase::Reset && step==0)gate.hold();
                }
            }
            void strength(float,std::stop_token stop) {
                ++strengthCalls;
                for(unsigned channel=0;channel<Channels;++channel) {
                    if(stop.stop_requested())return;
                    ++strengths;if(phase==Phase::Strength && channel==0)gate.hold();
                }
            }
        } fx{gate,phase};
        Stats stats;
        auto worker=std::make_unique<DenoiseWorker<Fx,Channels>>(fx,stats,1);
        struct Release {Gate& gate;~Release(){gate.release();}} release{gate};
        std::array<float,block*Channels> in{},out{};in.fill(.25f);out.fill(.75f);
        const bool wet=worker->process(in.data(),out.data(),phase==Phase::Run?1.f:.5f,phase==Phase::Reset,milliseconds(1));
        std::unique_lock lock(gate.mutex);
        const bool held=gate.changed.wait_for(lock,milliseconds(1000),[&]{return gate.entered;}) && !gate.returned;
        if(!held) {
            gate.released=true;lock.unlock();gate.changed.notify_all();worker.reset();
            require(false,"Cancellation fixture did not hold its fake vendor call");
        }
        const auto* stopping=&worker->stop_;
        std::atomic<bool> destroyed=false;
        std::thread destroyer([&]{worker.reset();destroyed=true;});
        // Holding the fake-call mutex keeps the worker alive while observing its private stop source.
        const auto deadline=Clock::now()+milliseconds(1000);
        while(!stopping->stop_requested() && Clock::now()<deadline)std::this_thread::yield();
        const bool stopped=stopping->stop_requested();
        const bool waited=stopped && !destroyed.load();
        gate.released=true;lock.unlock();gate.changed.notify_all();destroyer.join();
        require(stopped && waited && destroyed && !gate.timedOut,"Worker destruction must wait for the in-flight vendor call");
        require(!wet && std::all_of(out.begin(),out.end(),[](float value){return value==.75f;}),"Cancelled job must not publish its output");
        require(fx.runs==(phase==Phase::Run?1u:0u) && fx.resets==(phase==Phase::Reset?1u:0u) && fx.strengths==(phase==Phase::Strength?1u:0u),
                "Cancellation token must skip later reset steps and stereo channels");
        require(fx.runCalls==(phase==Phase::Run?1u:0u) && fx.resetCalls==(phase==Phase::Reset?1u:0u) && fx.strengthCalls==(phase==Phase::Strength?1u:0u),
                "Cancellation must skip stages following a held reset or strength change");
    };
    check.operator()<1>(Phase::Run);check.operator()<2>(Phase::Run);
    check.operator()<1>(Phase::Reset);check.operator()<2>(Phase::Reset);
    check.operator()<1>(Phase::Strength);check.operator()<2>(Phase::Strength);
    std::cout<<"PASS: mono/stereo cancellation skips later stages, reset steps and stereo channels; in-flight work stays owned until release\n";
}
}
// Developer-report timeline: minute summaries, incident seconds only, silent gaps named.
static void perfFormatTest() {
    std::vector<mic::PerfSecond> seconds;
    const uint64_t start=133000000000000000ull/600000000ull*600000000ull; // a whole UTC minute
    for(unsigned i=0;i<130;++i) {
        mic::PerfSecond s;s.utc=start+(i<120?i:i+40)*10000000ull;s.runMaxMs=1;s.processMaxMs=2;s.outMinMs=30;s.inMaxMs=10;
        if(i==5){s.late=3;s.runMaxMs=42;s.bufferedMin=12;s.bufferedMax=900;}
        if(i==70) s.gaps=1;
        seconds.push_back(s);
    }
    const auto text=mic::formatPerf(seconds);
    const auto lines=[&](const std::string& part){size_t n=0;for(size_t at=text.find(part);at!=std::string::npos;at=text.find(part,at+1))++n;return n;};
    if(text.rfind("perf: seconds=130 ",0)!=0 || lines("\nminute ")!=3 || lines(" run=42.0 ")!=2 || text.find(" late=3")==std::string::npos
        || text.find(" capture_gaps=1")==std::string::npos || text.find(" buf=12-900")==std::string::npos || text.find("incidents=3 ")==std::string::npos
        || text.find("no processed audio for 41 s")==std::string::npos) throw std::runtime_error("Perf timeline format:\n"+text);
    require(mic::formatPerf({})=="perf: no processed audio seconds\n","Empty perf");
}
// Sound black box: ring wrap, channel order and alignment, block CSV, and the pulse number that
// separates clean noise from a step on every 10 ms block boundary.
static void audioTraceTest() {
    auto trace=std::make_unique<mic::AudioTrace>();
    uint32_t seed=11;std::array<float,mic::block> x{},spiked{};
    const unsigned total=35*mic::rate/mic::block; // longer than the 30 s ring
    for(unsigned b=0;b<total;++b) {
        for(auto& v:x){seed=seed*1664525u+1013904223u;v=((seed>>8)/16777216.0f-0.5f)*0.1f;}
        if(b+1==total) x.back()=0.5f;
        spiked=x;spiked[0]+=0.3f;
        trace->write(mic::AudioTrace::Input,x.data(),mic::block);
        trace->write(mic::AudioTrace::Output,spiked.data(),mic::block);
        if(b+100>=total) trace->write(mic::AudioTrace::Denoiser,x.data(),mic::block);
        trace->mark({static_cast<uint8_t>(b%2?mic::AudioTrace::Denoised:mic::AudioTrace::CatchUp),static_cast<uint16_t>(b%1000),1,2,
            b+10<total?UINT32_MAX:300u+b%7,b+10<total?0u:960u});
    }
    std::vector<float> a(mic::block),b(mic::block);
    require(trace->latest(mic::AudioTrace::Input,a.data(),mic::AudioTrace::Output,b.data(),mic::block)==mic::block,"Trace pair copies the newest block");
    require(std::abs(a.back()-16384/32768.0f)<1e-4f && std::abs(b[0]-a[0]-0.3f)<1e-3f && std::abs(b[1]-a[1])<1e-4f,"Trace pair stays on one block timeline");
    const auto wav=std::filesystem::temp_directory_path()/("mnr-trace-"+std::to_string(GetCurrentProcessId())+".wav");
    const auto csvPath=std::filesystem::path(wav.wstring()+L".csv");
    const auto summary=trace->save(wav);
    std::ifstream in(wav,std::ios::binary);std::vector<char> bytes((std::istreambuf_iterator<char>(in)),{});in.close();
    std::ifstream csv(csvPath);size_t rows=0;for(std::string line;std::getline(csv,line);)++rows;csv.close();
    std::error_code ignored;std::filesystem::remove(wav,ignored);std::filesystem::remove(csvPath,ignored);
    constexpr size_t frames=mic::AudioTrace::length,taps=mic::AudioTrace::Taps;
    require(bytes.size()==44+frames*taps*2,"Sound trace WAV size");
    const auto at=[&](size_t frame,size_t tap){int16_t v;std::memcpy(&v,bytes.data()+44+(frame*taps+tap)*2,2);return v;};
    require(at(frames-1,mic::AudioTrace::Input)==16384,"Sound trace ends at the newest input sample");
    require(at(0,mic::AudioTrace::Denoiser)==0 && at(frames-1,mic::AudioTrace::Denoiser)==16384,"Short tap is right-aligned after silence");
    require(at(frames/2,mic::AudioTrace::Playout)==0,"Unwritten tap stays silent");
    require(rows==mic::AudioTrace::blocks+1,"Sound trace CSV keeps the newest 30 s of blocks");
    const auto pulse=[&](const char* tap){
        const auto from=summary.find(std::string("| ")+tap+" ");if(from==std::string::npos)return -1.0;
        const auto p=summary.find("pulse=",from);return p==std::string::npos?-1.0:std::stod(summary.substr(p+6));
    };
    if(pulse("in")<0.5 || pulse("in")>1.3 || pulse("out")<3 || summary.find("| mon empty")==std::string::npos
        || summary.find(" blocks=3000 ")==std::string::npos || summary.find(" tag_buffered=300-960")==std::string::npos || summary.find(" missed=0")==std::string::npos)
        throw std::runtime_error("Sound trace summary: "+summary);
}
// Host-to-engine TAG buffer diagnostics: a seqlock snapshot, refused mid-write or for another layout.
static void tagBufferTest() {
    mic::TagBufferV1 shared,read,sample;
    sample.running=1;sample.bufferFrames=1920;sample.framesBuffered=37;sample.clientPos=100;sample.devicePos=137;sample.overflows=2;sample.underflows=5;sample.transferred=123456789;
    mic::publishTagBuffer(shared,sample);
    require(mic::readTagBuffer(shared,read) && shared.sequence==2,"TAG buffer snapshot");
    require(read.bufferFrames==1920 && read.framesBuffered==37 && read.clientPos==100 && read.devicePos==137 &&
        read.overflows==2 && read.underflows==5 && read.transferred==123456789,"TAG buffer fields");
    shared.sequence=3;require(!mic::readTagBuffer(shared,read),"TAG buffer mid-write is refused");
    shared.sequence=4;shared.version=2;require(!mic::readTagBuffer(shared,read),"Unknown TAG buffer layout is refused");
}
// Small-offset resampler: a tone keeps its shape at +/-1000 ppm, chunking changes nothing.
static void driftResamplerTest() {
    double worst=-200;
    const auto residual=[](const std::vector<float>& y,double omega,size_t from,size_t to){
        // Least-squares fit of a sinusoid at the known frequency; returns error RMS relative to its amplitude, dB.
        double ss=0,cc=0,sc=0,ys=0,yc=0;
        for(size_t j=from;j<to;++j){const double s=std::sin(omega*j),c=std::cos(omega*j);ss+=s*s;cc+=c*c;sc+=s*c;ys+=y[j]*s;yc+=y[j]*c;}
        const double det=ss*cc-sc*sc,a=(ys*cc-yc*sc)/det,b=(yc*ss-ys*sc)/det;double err=0;
        for(size_t j=from;j<to;++j){const double e=y[j]-a*std::sin(omega*j)-b*std::cos(omega*j);err+=e*e;}
        return 10*std::log10(err/(to-from)/((a*a+b*b)/2));
    };
    for(const auto [hz,step]:{std::pair{1000.0,1.001},std::pair{8000.0,0.999},std::pair{1000.0,1.0}}) {
        constexpr size_t n=96000;std::vector<float> x(n);
        for(size_t i=0;i<n;++i)x[i]=static_cast<float>(0.5*std::sin(2*3.14159265358979323846*hz*i/48000));
        mic::DriftResampler whole(n),pieces(4096);std::vector<float> a(n*2),b(n*2);
        const unsigned count=whole.process(x.data(),n,step,a.data(),n*2);
        unsigned got=0,seed=3;
        for(size_t at=0;at<n;) {
            seed=seed*1664525u+1013904223u;const auto len=static_cast<unsigned>(std::min<size_t>(1+(seed>>20)%3000,n-at));
            got+=pieces.process(x.data()+at,len,step,b.data()+got,n*2-got);at+=len;
        }
        require(count==got && std::abs(count-(n-8)/step)<2,"Drift resampler output length");
        for(unsigned j=0;j<count;++j)if(std::abs(a[j]-b[j])>1e-6f)throw std::runtime_error("Drift resampler depends on packet sizes");
        a.resize(count);
        const double db=residual(a,2*3.14159265358979323846*hz/48000*step,1000,count-1000);
        if(db>-70) throw std::runtime_error("Drift resampler distortion "+std::to_string(db)+" dB at "+std::to_string(hz)+" Hz");
        worst=std::max(worst,db);
    }
    std::cout<<"PASS: drift resampler 1 kHz / 8 kHz at +/-1000 ppm, worst error "<<worst<<" dB, packet-size independent"<<std::endl;
}
// The whole TAG clock loop in simulation, as tagLoop runs it: microphone packets on their own clock,
// DSP blocks of 480, host writes every 2 ms (old microphone pacing unless the pacer engages), and
// Windows reading every 10 ms from a 960-frame buffer either a fixed 480 frames or everything written.
static void tagPacingTest() {
    struct Case {double ppm;bool fixed;unsigned start;bool engages;};
    for(const auto c:{Case{1000,true,900,true},Case{-60,true,500,true},Case{1000,false,0,false},Case{-60,false,0,false}}) {
        mic::DriftResampler resampler(4096);mic::TagPacer pacer;mic::TagClock clock;mic::Drift drift;double correction=0;
        std::vector<float> packet(480),resampled(1024);
        double micDebt=0,phase=0,captured=0,cleaned=1920;unsigned buffered=c.start,overflows=0,underflows=0,low=960,high=0,lastLead=0,driverUnderflows=0;
        double queueLow=1e9,queueHigh=0,ratioLow=1,ratioHigh=-1;bool everEngaged=false;
        constexpr unsigned target=1920,bufferFrames=960;
        for(unsigned tick=0;tick<150000;++tick) { // 2 ms ticks, 300 s
            const bool settled=tick>15000;
            micDebt+=96*(1+c.ppm*1e-6);
            while(micDebt>=480) {
                micDebt-=480;
                for(auto& v:packet){v=static_cast<float>(0.1*std::sin(phase));phase+=0.05;}
                captured+=pacer.engaged?resampler.process(packet.data(),480,pacer.step(),resampled.data(),1024):480;
            }
            while(captured>=480){captured-=480;cleaned+=480;}
            const unsigned frames=clock.take(0.002,pacer.engaged?pacer.writeCorrection:correction,480);
            cleaned-=frames;buffered+=frames;
            // The host reports after its write: a take-everything reader never shows 0 here.
            pacer.observe(std::min(buffered,bufferFrames),driverUnderflows);pacer.observeQueue(static_cast<size_t>(cleaned+captured));
            if(buffered>bufferFrames){if(settled)++overflows;buffered=bufferFrames;}
            if(tick%5==4) {
                if(!c.fixed) buffered=0;                                   // Windows takes everything
                else if(buffered<480){if(settled)++underflows;++driverUnderflows;buffered=0;}
                else buffered-=480;
            }
            if(tick%50==49) {
                correction=drift.update(cleaned-target);                    // the old microphone pacing
                if(pacer.update(target+240.0,bufferFrames,correction)) resampler.reset();
            }
            everEngaged=everEngaged||pacer.engaged;
            if(settled){low=std::min(low,buffered);high=std::max(high,buffered);queueLow=std::min(queueLow,cleaned);queueHigh=std::max(queueHigh,cleaned);}
            if(tick>120000 && pacer.engaged){ratioLow=std::min(ratioLow,pacer.inputCorrection);ratioHigh=std::max(ratioHigh,pacer.inputCorrection);}
            if(tick%5==3) lastLead=buffered;
        }
        // Engaged: the input ratio holds the microphone's offset within 300 ppm (0.5 cent; pitch changes
        // are heard from about 5 cents). Rare spikes come from 10 ms packets crossing 100 ms windows.
        const bool ratioOk=!c.engages || (std::abs(ratioLow*1e6-c.ppm)<300 && std::abs(ratioHigh*1e6-c.ppm)<300);
        const std::string at=std::to_string(c.ppm)+" ppm, "+(c.fixed?"fixed reads":"take-everything reads");
        if(pacer.engaged!=c.engages || (!c.engages && everEngaged) || overflows || underflows || queueLow<target-960 || queueHigh>target+960 || !ratioOk)
            throw std::runtime_error("TAG pacing at "+at+": engaged="+std::to_string(pacer.engaged)+" overflows="+std::to_string(overflows)+" underflows="+std::to_string(underflows)+
                " buffered="+std::to_string(low)+".."+std::to_string(high)+" queue="+std::to_string(queueLow)+".."+std::to_string(queueHigh)+" input="+std::to_string(ratioLow*1e6)+".."+std::to_string(ratioHigh*1e6));
        std::cout<<"PASS: TAG pacing at "<<at<<": "<<(pacer.engaged?"engaged":"microphone pacing")<<", buffered "<<low<<".."<<high<<" of 960, queue "<<queueLow<<".."<<queueHigh;
        if(c.engages) std::cout<<", input "<<ratioLow*1e6<<".."<<ratioHigh*1e6<<" ppm";
        std::cout<<std::endl;
    }
}
// TagRoom against three readers of the 960-frame buffer, in 0.5 ms steps with tagLoop's wakes (2 ms
// timer plus the microphone event): Windows reading a packet behind the writes, 2.5 ms after the
// write that completes the next packet (the 1080 Ti report); a fixed-rate reader slower than the
// writes; and a driver that only reads after a write overflows the buffer, where the limit must
// give up. The engine sees the host's report, optionally one publication old.
static void tagRoomTest() {
    struct Case {const char* name;int reader;bool limit,stale,overwrites,off;};
    for(const auto c:{Case{"reads a packet behind, no limit",0,false,false,true,false},Case{"reads a packet behind",0,true,false,false,false},
                      Case{"reads a packet behind, old report",0,true,true,false,false},Case{"slow fixed reads",1,true,false,false,false},
                      Case{"reads need the overwrite",2,true,false,true,true}}) {
        mic::TagRoom room;mic::TagClock clock;
        constexpr unsigned capacity=960,steps=120000; // 60 s
        unsigned unread=480,cursor=0,overwritten=0,readDue=UINT_MAX,holds=0;uint64_t written=0;
        unsigned report[2]={unread,cursor},old[2]={unread,cursor};
        const auto publish=[&]{old[0]=report[0];old[1]=report[1];report[0]=unread;report[1]=cursor;};
        double sinceWake=0;
        for(unsigned step=0;step<steps;++step) {
            sinceWake+=0.0005;
            if(c.reader==1?step%20==7:step==readDue) if(unread>=480) unread-=480;
            if(step%4==2) publish(); // the host's own 2 ms timer
            if(step%4 && step%20!=1) continue;
            const double elapsed=sinceWake;sinceWake=0;
            const unsigned* seen=c.stale?old:report;
            const unsigned space=c.limit?room.room(seen[0],seen[1],capacity,elapsed):UINT_MAX;
            const unsigned frames=clock.take(elapsed,c.reader==1?0.002:0,std::min(480u,space));
            if(space<480 && clock.pending>=1) ++holds;
            if(!frames) continue;
            const bool over=unread+frames>capacity;
            if(over) overwritten+=unread+frames-capacity;
            unread=std::min(unread+frames,capacity);cursor=(cursor+frames)%capacity;
            const uint64_t before=written;written+=frames;room.wrote(frames,capacity);
            // Reader 2 only reads once a write has overflowed the buffer.
            if(c.reader==0?written/480>before/480:c.reader==2 && over) readDue=step+5;
            publish();
        }
        const uint64_t expected=uint64_t{steps}*24;
        if((overwritten!=0)!=c.overwrites || room.off!=c.off || (c.reader!=1 && written+9600<expected))
            throw std::runtime_error(std::string("TAG room, ")+c.name+": overwritten="+std::to_string(overwritten)+" off="+std::to_string(room.off)+
                " written="+std::to_string(written)+" of "+std::to_string(expected));
        std::cout<<"PASS: TAG room, "<<c.name<<": overwritten "<<overwritten<<", holds "<<holds<<", limit "<<(!c.limit?"none":room.off?"gave up":"on")<<std::endl;
    }
}
static void selfTest() {
    perfFormatTest();
    tagBufferTest();
    driftResamplerTest();
    tagPacingTest();
    tagRoomTest();
    audioTraceTest();
    const std::vector<mic::Device> choices={{L"one",L"HyperX A"},{L"two",L"HyperX B"}};
    require(mic::preferredDevice(choices,L"two",L"HyperX")==1,"Saved endpoint wins over name hint");
    require(mic::preferredDevice(choices,L"missing",L"HyperX")==-1,"Missing endpoint must not switch microphones");
    require(mic::preferredDevice(choices,L"",L"HyperX")==0,"First-run device suggestion");
    require(!mic::dspBehind(mic::block*3,40) && !mic::dspBehind(mic::block*4,10),"Ordinary capture bursts stay denoised");
    require(mic::dspBehind(mic::block*5,40) && mic::dspBehind(mic::block*26,40) && !mic::dspBehind(mic::block*8,80),"A stalled denoiser catches up dry");
    mic::TagClock clock;
    unsigned frames=clock.take(0.014,0,480);
    require(frames==480 && clock.pending>191.9,"TAG late wake retains clock debt");
    for(int i=0;i<43;++i) frames+=clock.take(0.002,0,480);
    require(std::abs(static_cast<double>(frames)+clock.pending-4800)<0.001,"TAG elapsed time is not discarded");
    mic::Ring<8> ring;
    float in[]={0,1,2,3,4,5,6,7}, out[8]{};
    require(ring.push(in,8),"fill"); require(!ring.push(in,1),"reject overflow");
    require(ring.pop(out,5) && out[4]==4,"read order");
    require(ring.push(in,5),"wrap push"); require(ring.pop(out,8),"wrap pop");
    require(out[0]==5 && out[2]==7 && out[3]==0 && out[7]==4,"wrap order");
    require(!ring.pop(out,1),"reject underflow");
    ring.push(in,8); require(ring.trim(3)==5,"bounded latency discard");
    require(ring.pop(out,3) && out[0]==5,"discard order");
    // Concurrent sequence check catches overwrite/order defects across repeated wraps.
    mic::Ring<1024> concurrent;
    std::thread producer([&]{ for(int i=0;i<200000;++i) { float v=static_cast<float>(i); while(!concurrent.push(&v,1)) std::this_thread::yield(); } });
    bool ordered=true;
    for(int i=0;i<200000;++i) { float v=0; while(!concurrent.pop(&v,1)) std::this_thread::yield(); if(v!=static_cast<float>(i)) ordered=false; }
    producer.join(); require(ordered,"SPSC sequence");
    for(double mismatch:{-0.001,0.001}) {
        mic::Drift drift; double queue=960, correction=0;
        for(int i=0;i<6000;++i) { queue+=4800*(mismatch-correction); correction=drift.update(queue-960); }
        require(std::abs(queue-960)<20 && std::abs(correction-mismatch)<0.0001,"clock drift convergence");
    }
    std::cout<<"PASS: bounded queue, wrapping, concurrent ordering, +/-1000 ppm drift, TAG late-wake clock\n";
}
static void protocolTest() {
    {
        mic::DefaultClaim claim;ULONGLONG now=1000;
        for(unsigned i=0;i<20;++i,now+=30000) require(claim.take(now),"A replugged headset never pauses the default microphone guard");
        unsigned taken=0;const auto fight=now;
        for(;now<fight+600000;now+=500) taken+=claim.take(now);
        require(taken==5,"A program forcing its own default gets it after five takes");
        for(;now<fight+6*601000;now+=500) taken+=claim.take(now);
        require(taken>=6 && taken<=11,"After a fight the guard tries once per pause");
        require(mic::tagCrashDelay(0,true)==2000 && mic::tagCrashDelay(1,true)==15000 && mic::tagCrashDelay(2,true)==60000 && mic::tagCrashDelay(0,false)==60000,"Host restart backoff");
        require(mic::tagControllerPatience(true)>=240000 && mic::tagControllerPatience(false)==15000,"A bound microphone outlives a four-minute Windows Audio stall");
    }
    {
        GUID generation{},old{};CoCreateGuid(&generation);CoCreateGuid(&old);
        mic::TagRecoveryBudget budget{generation,1};
        require(!budget.take(old) && budget.used==0,"Old generation cannot consume recovery");
        require(budget.take(generation),"Recovery consumes durable budget");
        mic::TagRecoveryBudget restored{};memcpy(&restored,&budget,sizeof(budget));
        require(restored.take(generation) && restored.take(generation) && !restored.take(generation),"Deserialized budget retains exactly three retries");
        restored.missingAt=100;restored.refresh();restored.refresh();
        require(restored.current(generation) && restored.used==0 && restored.missingAt==0,"Repeated launch refresh retains the pending worker generation");
        require(!restored.take(old) && restored.take(generation),"Refreshed recovery accepts only its current generation");
        restored.active=0;restored.refresh();
        require(!restored.take(generation),"Stop cancels delayed recovery even with tickets left");
    }
    {
        using ThinAudioGateway::VirtualLineDesc;
        auto line=[](unsigned id,bool capture,const wchar_t* name){VirtualLineDesc l{};l.Id=id;l.Capture=capture;l.Type=capture?ThinAudioGateway::VLT_Microphone:ThinAudioGateway::VLT_Headphones;wcscpy_s(l.KsName,name);return l;};
        std::vector<VirtualLineDesc> lines={line(1,true,L"TAG Microphone"),line(2,false,L"TAG Speakers"),line(9,true,L"Other")};
        const auto repair=mic::tagLineRepair(lines,1,2);
        require(repair.microphone==3 && repair.headphones==4 && repair.remove==std::vector<unsigned>{1},"Explicit repair removes only exact default input, migrates reserved IDs and preserves foreign lines");
        auto legacy=std::vector<VirtualLineDesc>{line(1,true,L"MicNoize Microphone"),line(2,false,L"MicNoize Headphones")};
        require(mic::tagLegacyRestartSafe(legacy),"Legacy rollback may restart over only its own lines");
        require(!mic::tagLegacyRestartSafe(lines),"Legacy rollback refuses foreign/default devices");
        const auto migrated=mic::tagLineRepair(legacy,1,2);
        require(migrated.microphone==3 && migrated.headphones==4 && migrated.remove.size()==2,"Explicit repair migrates both legacy own lines");
        auto stable=std::vector<VirtualLineDesc>{line(2,false,L"TAG Speakers"),line(3,true,L"MicNoize Microphone"),line(4,false,L"MicNoize Headphones")};
        require(mic::tagLegacyRestartSafe(stable),"Hash-pinned published legacy core preserves TAG defaults with a unique own input");
        auto unsafeLegacy=stable;unsafeLegacy.push_back(line(9,true,L"MicNoiseReducer Old"));
        require(!mic::tagLegacyRestartSafe(unsafeLegacy),"Legacy rollback refuses obsolete lines it would delete");
        const auto repeated=mic::tagLineRepair(stable,3,4);
        require(repeated.remove.empty() && repeated.microphone==3 && repeated.headphones==4,"Repeated line repair preserves stable microphone and headphones");
        legacy.push_back(line(3,true,L"MicNoize Microphone"));bool ambiguous=false;
        require(!mic::tagLegacyRestartSafe(legacy),"Legacy rollback refuses ambiguous capture identity");
        try{mic::tagLineRepair(legacy,1,2);}catch(const std::exception&){ambiguous=true;}
        require(ambiguous,"Line repair refuses ambiguous own identity before deletion");
        require(mic::tagLineIdentity(lines,true,3)==3,"Reboot restores saved line, not max ID plus one");
        std::reverse(lines.begin(),lines.end());
        require(mic::tagLineIdentity(lines,true,3)==3,"Driver enumeration order does not change identity");
        require(mic::tagLineIdentity({},true,0)==3,"Fresh allocation avoids driver startup IDs");
        require(mic::tagLineIdentity(lines,false,0,3)==4,"Headphone reservation avoids microphone and defaults");
        lines.push_back(line(3,true,L"MicNoize Microphone"));
        wcscpy_s(lines.back().EpName,L"User renamed it");
        require(mic::tagLineIdentity(lines,true,3)==3,"Reuse healthy renamed endpoint line");
        auto rejected=[&](unsigned saved){try{mic::tagLineIdentity(lines,true,saved);return false;}catch(const std::exception&){return true;}};
        require(rejected(7),"Saved and existing identity disagreement rejected");
        lines.back()=line(3,true,L"Other microphone");
        require(rejected(3),"Occupied saved ID rejected instead of migrating endpoint");
        lines.back()=line(3,true,L"MicNoize Microphone");lines.push_back(line(4,true,L"MicNoize Microphone"));
        require(rejected(3),"Duplicate own topology rejected");
    }
    {
        const auto previous=mic::environment(L"MNR_TAG_HOST_PATH");
        _wputenv_s(L"MNR_TAG_HOST_PATH",L"C:/Mic Noize/current/../current/mic_tag_host.exe");
        const auto path=mic::tagHostPath();_wputenv_s(L"MNR_TAG_HOST_PATH",previous.c_str());
        require(path.native()==L"C:\\Mic Noize\\current\\mic_tag_host.exe","Host ownership normalizes Windows separators and lexical components");
    }
    require(mic::tagHostMode(L" --stop \t")==L"--stop","Host tolerates PowerShell trailing whitespace");
    require(mic::tagHostMode(L"\"--task-start\" ")==L"--task-start","Host accepts quoted command");
    require(mic::tagHostMode(L"  ").empty(),"Host default command");
    bool invalidArgs=false;try{mic::tagHostMode(L"--stop extra");}catch(const std::exception&){invalidArgs=true;}
    require(invalidArgs,"Host rejects extra command arguments");
    require(mic::tagTransientStartup("driver HRESULT 0x80070490"),"late driver retries");
    require(!mic::tagTransientStartup("access HRESULT 0x80070005"),"access denied does not retry as missing driver");
    require(!mic::tagTransientStartup("API DLL HRESULT 0x8007007E"),"Missing runtime files require repair, not endless driver polling");
    GUID host{},first{},second{};require(SUCCEEDED(CoCreateGuid(&host)) && SUCCEEDED(CoCreateGuid(&first)) && SUCCEEDED(CoCreateGuid(&second)),"IPC test GUIDs");
    mic::TagSession session{host};mic::TagPacketV2 packet;packet.host=host;packet.connection=first;packet.request=1;packet.deadline=1500;
    require(session.accept(packet,1,1000),"IPC connect");
    require(!session.accept(packet,1,1000),"IPC duplicate connect rejected");
    packet.request=2;packet.frames=1;packet.samples[0]=0.25f;
    require(session.accept(packet,2,1100),"IPC valid audio");
    require(!session.accept(packet,2,1100),"IPC duplicate audio rejected");
    packet.request=3;packet.deadline=1099;
    require(!session.accept(packet,2,1100),"IPC expired request rejected");
    packet.deadline=1500;packet.bytes=0;
    require(!session.accept(packet,2,1100),"IPC size rejected");packet.bytes=sizeof(packet);
    packet.version=1;require(!session.accept(packet,2,1100),"IPC old version rejected");packet.version=2;
    packet.host=second;require(!session.accept(packet,2,1100),"IPC old host rejected");packet.host=host;
    packet.frames=16385;require(!session.accept(packet,2,1100),"IPC oversized block rejected before samples");packet.frames=1;
    packet.samples[0]=std::numeric_limits<float>::quiet_NaN();require(!session.accept(packet,2,1100),"IPC NaN rejected");packet.samples[0]=0;
    packet.connection=second;packet.request=1;packet.frames=0;
    require(session.accept(packet,1,1100),"IPC new connection");
    packet.connection=first;packet.request=4;
    require(!session.accept(packet,3,1100) && session.connection==second,"IPC old Stop cannot close new connection");
    packet.connection=second;packet.request=2;packet.frames=8193;
    require(!session.accept(packet,2,1100,true),"IPC headphone frame bound");
    packet.frames=0;require(session.accept(packet,4,1100,true),"IPC headphone status");
    session.reply(packet);require(packet.ack==2 && packet.ackConnection==second && packet.ackHost==host,"IPC response identity");

    const auto name=L"Local\\MicNoize.ProtocolCheck."+std::to_wstring(GetCurrentProcessId());
    mic::TagLink server(true,false,name.c_str());
    {mic::TagLink::Lock lock(server,100);*server.packet={};server.packet->host=host;}
    mic::TagLink client(false,false,name.c_str());
    std::string serverError;
    std::jthread responder([&] {
        try {
            require(WaitForSingleObject(server.request,1000)==WAIT_OBJECT_0,"IPC test request");
            {mic::TagLink::Lock lock(server,100);server.packet->ackHost=host;server.packet->ackConnection=server.packet->connection;server.packet->ack=0;}
            SetEvent(server.response);Sleep(30);
            {mic::TagLink::Lock lock(server,100);server.packet->result=0;mic::TagSession{host}.reply(*server.packet);}
            SetEvent(server.response);
        }catch(const std::exception& error){serverError=error.what();}
    });
    const auto started=std::chrono::steady_clock::now();const auto result=client.command(1);responder.join();
    // GetTickCount64 can report 16 ms for a real 30 ms wait.
    const auto elapsedMs=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count();
    if(!serverError.empty() || result!=0 || elapsedMs<25)throw std::runtime_error("IPC ignores stale response event: result="+std::to_string(result)+
        " elapsed_ms="+std::to_string(elapsedMs)+" server="+serverError);
    bool expired=false;try{client.command(4);}catch(...){expired=true;}
    require(expired && !client.usable(),"IPC timeout poisons old connection");
    {mic::TagLink::Lock lock(server,100);require(!mic::TagSession{host}.accept(*server.packet,4,GetTickCount64()),"IPC timed-out queued command rejected");}
    std::thread abandoned([&]{if(server.lock(100)){server.packet->frames=0xffffffff;server.packet->command=2;}});abandoned.join();
    {mic::TagLink::Lock lock(server,100);require(!mic::TagSession{host}.accept(*server.packet,2,GetTickCount64()),"IPC abandoned partial command rejected");}
    std::cout<<"PASS: IPC v2 bounds, NaN, old host/connection/Stop, duplicate and expired requests, stale responses, abandoned mutex\n";
}
int main(int argc,char** argv) {
    try {
        if(argc==4 && std::string(argv[1])=="--headphones-check") {
            const auto outputs=mic::devices(false);const auto index=std::stoi(argv[2]);
            require(index>=0 && static_cast<size_t>(index)<outputs.size(),"Headphone output index");
            mic::checkHeadphones(outputs[index].id,std::stoi(argv[3])!=0);return 0;
        }
        if(argc==2 && std::string(argv[1])=="--discord-capture") { mic::checkDiscordCapture(5); return 0; }
        if(argc==2 && std::string(argv[1])=="--self-test") { selfTest(); denoisePlayoutTest(); denoiseWorkerTest(); stereoDenoiseWorkerTest(); mic::checkDenoiseCancellation(); protocolTest(); return 0; }
        if(argc==2 && std::string(argv[1])=="--tag-level-check") { mic::checkTagLevel(); return 0; }
        if(argc==2 && std::string(argv[1])=="--tag-level-watch-check") { mic::checkTagLevelWatch(); return 0; }
        if(argc==2 && std::string(argv[1])=="--rvc-check") { mic::checkRvc(); return 0; }
        if(argc==2 && std::string(argv[1])=="--denoise-continuity") {
            mic::Config config;config.sdk=mic::projectRoot()/L"vendor/nvidia-afx-3.0.0";
            mic::checkDenoiseContinuity(config);return 0;
        }
        if(argc>=6 && argc<=8 && std::string(argv[1])=="--bench-afx") {
            const auto option=[&](const char* name){for(int i=6;i<argc;++i) if(std::string(argv[i])==name) return true;return false;};
            std::ifstream input(mic::wide(argv[2]),std::ios::binary);
            require(static_cast<bool>(input),"Cannot open PCM packet recording");
            std::vector<float> samples;
            while(input.peek()!=EOF) {
                uint64_t qpc; uint32_t frames,flags;
                input.read(reinterpret_cast<char*>(&qpc),8); input.read(reinterpret_cast<char*>(&frames),4); input.read(reinterpret_cast<char*>(&flags),4);
                require(input && frames>0 && frames<=mic::rate && samples.size()+frames<=mic::rate*600,"Invalid PCM packet header");
                const auto start=samples.size(); samples.resize(start+frames);
                input.read(reinterpret_cast<char*>(samples.data()+start),frames*sizeof(float));
                require(static_cast<bool>(input),"Truncated PCM packet");
            }
            const int seconds=std::stoi(argv[3]); require(seconds>0 && seconds<=600,"Benchmark duration");
            mic::Config config; config.version=option("v1")?1:2; config.sdk=mic::projectRoot()/L"vendor/nvidia-afx-3.0.0"; config.cudaGraphs=std::stoi(argv[4]);
            // storm: a reset every 100 ms, the upper bound of a capture-gap burst under a game.
            mic::benchmarkAfx(config,samples,seconds,mic::wide(argv[5]),option("churn") || option("storm"),option("storm")?10:250);
            std::cout<<"Benchmark saved\n"; return 0;
        }
        auto inputs=mic::devices(true), outputs=mic::devices(false);
        if(argc==4 && std::string(argv[1])=="--monitor-check") {
            const int index=std::stoi(argv[2]);require(index>=0 && static_cast<size_t>(index)<inputs.size(),"input index");
            mic::Config config;config.input=inputs[index].id;config.tag=std::string(argv[3])=="TAG";
            if(config.tag)config.output=L"TAG";
            else {const int out=std::stoi(argv[3]);require(out>=0&&static_cast<size_t>(out)<outputs.size(),"output index");config.output=outputs[out].id;}
            config.version=2;config.sdk=mic::projectRoot()/L"vendor/nvidia-afx-3.0.0";
            config.tagSdk=mic::projectRoot()/L"vendor/tag-2.0.0.1903-demo";
            mic::Engine engine;mic::Monitor monitor(engine);engine.start(config);
            for(unsigned i=0;i<100 && engine.running() && engine.state==1;++i)std::this_thread::sleep_for(std::chrono::milliseconds(100));
            require(engine.running(),mic::utf8(engine.status()).c_str());
            for(unsigned cycle=0;cycle<2;++cycle){
                monitor.start(config.output);
                for(unsigned i=0;i<50 && monitor.state==1;++i)std::this_thread::sleep_for(std::chrono::milliseconds(100));
                require(monitor.state==2,mic::utf8(monitor.message()).c_str());
                std::this_thread::sleep_for(std::chrono::seconds(2));
                require(monitor.frames>48000,"Monitor did not render audio");
                require(engine.stats.outputActive,"Monitoring alone must activate the virtual microphone");
                engine.muted=true;std::this_thread::sleep_for(std::chrono::milliseconds(500));
                require(monitor.renderedPeak==0,"Monitor must honor final Mute");
                if(cycle==0)monitor.stop();else engine.stop();
                for(unsigned i=0;i<20 && monitor.state!=0;++i)std::this_thread::sleep_for(std::chrono::milliseconds(100));
                require(monitor.state==0,"Monitor must stop with the engine");
                std::cout<<"cycle="<<cycle<<" monitor_frames="<<monitor.frames<<" muted_peak="<<monitor.renderedPeak<<'\n';
                engine.muted=false;
            }
            require(engine.stats.underruns==0 && engine.stats.drops==0,"Monitoring disrupted the main audio path");
            std::cout<<"PASS: monitor-only client, toggle/restart, final Mute, engine Stop\n";return 0;
        }
        if(argc==3 && std::string(argv[1])=="--tag-reconnect") {
            // The host drops a producer after 50 ms without data. A stalled output thread must
            // re-register and continue instead of ending the session.
            const int index=std::stoi(argv[2]);require(index>=0 && static_cast<size_t>(index)<inputs.size(),"input index");
            mic::ensureTagHost();
            std::wstring endpoint;
            for(unsigned i=0;i<50 && endpoint.empty();++i) {
                for(const auto& d:mic::devices(true)) if(d.name.find(L"Thin Audio Gateway")!=std::wstring::npos) endpoint=d.id;
                if(endpoint.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            require(!endpoint.empty(),"TAG must already be active while processing is stopped");
            Received received;std::atomic<unsigned> phase=0;
            std::jthread receiver([&](std::stop_token s){receive(s,endpoint,received,nullptr,false,48000,2,&phase);});
            mic::Config config;config.input=inputs[index].id;config.output=L"TAG";config.tag=true;config.version=2;
            config.sdk=mic::projectRoot()/L"vendor/nvidia-afx-3.0.0";
            config.tagSdk=mic::projectRoot()/L"vendor/tag-2.0.0.1903-demo";
            mic::Engine engine;engine.start(config);
            for(unsigned i=0;i<100 && engine.running() && !engine.stats.outputActive;++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            require(engine.stats.outputActive,"TAG client did not become active");
            phase=1;std::this_thread::sleep_for(std::chrono::seconds(2));
            require(engine.running(),mic::utf8(engine.status()).c_str());
            require(engine.stats.tagReconnects==0,"Reconnect counted without a stall");
            const unsigned stalls[]={120,400};
            for(unsigned i=0;i<2;++i) {
                phase=2+i;engine.testStallMs=stalls[i];
                std::this_thread::sleep_for(std::chrono::milliseconds(1500));
                require(engine.running(),mic::utf8(engine.status()).c_str());
                require(engine.stats.tagReconnects==i+1,"Stalled output thread did not re-register with the host");
                std::cout<<"stall_ms="<<stalls[i]<<" reconnects="<<engine.stats.tagReconnects<<" late_ticks="<<engine.stats.tagLateTicks
                    <<" underruns="<<engine.stats.underruns<<" drops="<<engine.stats.drops<<" discontinuities="<<engine.stats.discontinuities
                    <<" TAG_gaps="<<engine.stats.tagDriverGaps<<'\n'<<std::flush;
            }
            engine.stop();receiver.request_stop();receiver.join();
            require(received.error.empty(),received.error.c_str());
            for(unsigned i=1;i<4;++i) {
                std::cout<<"phase="<<i<<" frames="<<received.phaseFrames[i]<<" peak="<<received.phasePeak[i]<<'\n';
                require(received.phaseFrames[i]>48000,"Receiving client lost the stream around a stall");
            }
            std::cout<<"PASS: 120 ms and 400 ms output stalls survived; session continued with the same host\n";
            return 0;
        }
        if(argc==3 && std::string(argv[1])=="--persistent-tag") {
            const int index=std::stoi(argv[2]);require(index>=0 && static_cast<size_t>(index)<inputs.size(),"input index");
            mic::ensureTagHost();
            std::wstring endpoint;
            for(unsigned i=0;i<50 && endpoint.empty();++i) {
                for(const auto& d:mic::devices(true)) if(d.name.find(L"Thin Audio Gateway")!=std::wstring::npos) endpoint=d.id;
                if(endpoint.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            require(!endpoint.empty(),"TAG must already be active while processing is stopped");
            auto sameEndpoint=[&]{
                bool found=false;
                for(const auto& d:mic::devices(true)) if(d.id==endpoint) found=true;
                require(found,"TAG endpoint changed/disappeared after engine Stop");
            };
            Received received;std::atomic<unsigned> phase=0;
            std::jthread receiver([&](std::stop_token s){receive(s,endpoint,received,nullptr,false,48000,2,&phase);});
            mic::Config config;config.input=inputs[index].id;config.output=L"TAG";config.tag=true;config.version=2;
            config.sdk=mic::projectRoot()/L"vendor/nvidia-afx-3.0.0";
            config.tagSdk=mic::projectRoot()/L"vendor/tag-2.0.0.1903-demo";
            std::this_thread::sleep_for(std::chrono::seconds(2));
            for(unsigned cycle=0;cycle<2;++cycle) {
                phase=cycle*2+1;
                // Destroy the entire engine between cycles, while retaining the same
                // already-open WASAPI capture client throughout the test.
                {
                    mic::Engine engine;engine.start(config);
                    for(unsigned i=0;i<100 && engine.running() && !engine.stats.outputActive;++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    require(engine.stats.outputActive,"Persistent TAG client did not survive engine start");
                    std::this_thread::sleep_for(std::chrono::seconds(3));
                    require(engine.running(),mic::utf8(engine.status()).c_str());
                    require(engine.stats.underruns==0 && engine.stats.drops==0 && engine.stats.tagDriverGaps==0,"Persistent TAG audio gaps");
                    engine.stop();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                phase=cycle*2+2;sameEndpoint();
                std::this_thread::sleep_for(std::chrono::seconds(2));
            }
            receiver.request_stop();receiver.join();
            require(received.error.empty(),received.error.c_str());
            for(unsigned i=0;i<5;++i) {
                require(received.phaseFrames[i]>48000,"Existing client stopped receiving frames");
                if(i%2==0)require(received.phasePeak[i]==0,"Stopped engine must produce exact silence");
                std::cout<<"phase="<<i<<" frames="<<received.phaseFrames[i]<<" peak="<<received.phasePeak[i]<<'\n';
            }
            std::cout<<"PASS: same endpoint "<<mic::utf8(endpoint)<<", continuously open client, two engine lifetimes, stopped silence\n";
            return 0;
        }
        if(argc==3 && std::string(argv[1])=="--lifecycle-tag") {
            const int index=std::stoi(argv[2]); require(index>=0 && static_cast<size_t>(index)<inputs.size(),"input index");
            mic::Config config; config.input=inputs[index].id; config.output=L"TAG"; config.tag=true; config.version=2;
            config.sdk=mic::projectRoot()/L"vendor/nvidia-afx-3.0.0"; config.tagSdk=mic::projectRoot()/L"vendor/tag-2.0.0.1903-demo";
            mic::Engine engine; auto bad=config; bad.input=L"{0.0.1.00000000}.{00000000-0000-0000-0000-000000000000}";
            engine.start(bad);
            for(int i=0;i<100 && engine.running();++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            require(!engine.running() && engine.status().find(L"Selected endpoint disconnected")!=std::wstring::npos,"Missing input must fail, never select another microphone");
            engine.stop();
            for(unsigned cycle=0;cycle<12;++cycle) {
                if(cycle%4==0) {
                    engine.start(config);
                    for(int i=0;i<100 && engine.running() && engine.stats.inputPeriodMs==0;++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    require(engine.running() && engine.stats.inputPeriodMs>0,"TAG start/restart failed");
                }
                std::wstring endpoint;
                for(int i=0;i<100 && endpoint.empty();++i) {
                    require(engine.running(),mic::utf8(engine.status()).c_str());
                    for(const auto& d:mic::devices(true)) if(d.name.find(L"Thin Audio Gateway")!=std::wstring::npos) endpoint=d.id;
                    if(endpoint.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
                require(!endpoint.empty(),"TAG endpoint missing");
                const bool mute=cycle%4==1; engine.muted=mute;
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                const unsigned rate=cycle%2?44100:48000; const WORD channels=cycle%2?1:2;
                Received received;
                std::jthread receiver([&](std::stop_token s){receive(s,endpoint,received,nullptr,false,rate,channels);});
                std::this_thread::sleep_for(std::chrono::seconds(2));
                require(engine.stats.outputActive,"TAG output must report the connected client");
                require(!mute || engine.stats.outputPeak==0,"Muted output meter must show silence");
                receiver.request_stop(); receiver.join();
                require(received.error.empty(),received.error.c_str()); require(received.frames>rate,"Client reconnect lost audio");
                require(!mute || received.peak==0,"Mute leaked audio");
                require(engine.running(),mic::utf8(engine.status()).c_str());
                require(engine.stats.underruns==0 && engine.stats.drops==0 && engine.stats.tagDriverGaps==0,"Lifecycle audio gaps");
                std::cout<<"cycle="<<cycle+1<<" rate="<<rate<<" channels="<<channels<<" mute="<<mute<<" frames="<<received.frames<<" peak="<<received.peak<<"\n"<<std::flush;
                if(cycle%4==3) {
                    engine.stop();
                    require(!engine.stats.outputActive && engine.stats.outputPeak==0 && engine.stats.outputQueue==0,"Stopped output must clear active state and meters");
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
            std::cout<<"PASS: missing input, recovery, 3 engine starts, 12 client connections, 48k stereo/44.1k mono, mute\n";
            return 0;
        }
        if(argc==4 && std::string(argv[1])=="--receive") {
            const int index=std::stoi(argv[2]), seconds=std::stoi(argv[3]);
            require(index>=0 && static_cast<size_t>(index)<inputs.size() && seconds>0 && seconds<=3600,"receiver arguments");
            Received received;
            std::jthread receiver([&](std::stop_token s){receive(s,inputs[index].id,received);});
            std::this_thread::sleep_for(std::chrono::seconds(seconds));
            receiver.request_stop(); receiver.join();
            require(received.error.empty(),received.error.c_str());
            require(received.frames>mic::rate,"No audio received");
            std::cout<<"received_frames="<<received.frames<<" peak="<<received.peak<<" (not recorded)\n";
            return 0;
        }
        if(argc==5 && std::string(argv[1])=="--probe-cable") {
            int out=std::stoi(argv[2]), in=std::stoi(argv[3]);
            require(out>=0 && static_cast<size_t>(out)<outputs.size() && in>=0 && static_cast<size_t>(in)<inputs.size(),"probe indices");
            probeCable(outputs[out],inputs[in],mic::wide(argv[4])); return 0;
        }
        const bool routes=argc==7 && std::string(argv[1])=="--record-routes";
        if((argc==5 && std::string(argv[1])=="--record-pair") || routes) {
            int a=std::stoi(argv[2]), b=std::stoi(argv[3]);
            require(a>=0 && b>=0 && static_cast<size_t>(a)<inputs.size() && static_cast<size_t>(b)<inputs.size(),"capture indices");
            int broadcast=routes?std::stoi(argv[4]):0, loopback=routes?std::stoi(argv[5]):0;
            require(!routes || (broadcast>=0 && static_cast<size_t>(broadcast)<inputs.size() && loopback>=0 && static_cast<size_t>(loopback)<outputs.size()),"comparison endpoint indices");
            const std::filesystem::path folder=mic::wide(argv[routes?6:4]);
            require(!std::filesystem::exists(folder),"Use a new recording directory");
            std::filesystem::create_directories(folder);
            std::atomic<bool> record=false; Received raw,processed,bc,lb;
            std::jthread t1([&](std::stop_token s){receive(s,inputs[a].id,raw,&record);});
            std::jthread t2([&](std::stop_token s){receive(s,inputs[b].id,processed,&record);});
            std::jthread t3,t4;
            if(routes) {
                t3=std::jthread([&](std::stop_token s){receive(s,inputs[broadcast].id,bc,&record);});
                t4=std::jthread([&](std::stop_token s){receive(s,outputs[loopback].id,lb,&record,true);});
            }
            auto ready=[&]{return raw.ready && processed.ready && (!routes || (bc.ready && lb.ready));};
            for(int i=0;i<100 && !ready();++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            require(ready(),"All receivers must initialize");
            std::ofstream endpoints(folder/L"endpoints.txt");
            endpoints<<"raw: "<<mic::utf8(inputs[a].name)<<"\nprocessed: "<<mic::utf8(inputs[b].name)<<"\n";
            if(routes) endpoints<<"broadcast: "<<mic::utf8(inputs[broadcast].name)<<"\nloopback: "<<mic::utf8(outputs[loopback].name)<<"\n";
            std::ofstream(folder/L"ready").put('1');
            std::cout<<"READY; create "<<mic::utf8((folder/L"go").wstring())<<" to capture 14 seconds\n"<<std::flush;
            for(int i=0;i<3000 && !std::filesystem::exists(folder/L"go");++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            require(std::filesystem::exists(folder/L"go"),"Recording trigger timed out");
            record=true; std::this_thread::sleep_for(std::chrono::seconds(14)); record=false;
            t1.request_stop(); t2.request_stop(); t1.join(); t2.join();
            if(routes) { t3.request_stop(); t4.request_stop(); t3.join(); t4.join(); }
            saveRecording(folder/L"raw.pcmq",raw); saveRecording(folder/L"processed.pcmq",processed);
            if(routes) { saveRecording(folder/L"broadcast.pcmq",bc); saveRecording(folder/L"loopback.pcmq",lb); }
            std::cout<<"SAVED raw_samples="<<raw.audio.size()<<" processed_samples="<<processed.audio.size()<<"\n";
            return 0;
        }
        if(argc==2 && std::string(argv[1])=="--list") {
            for(size_t i=0;i<inputs.size();++i) std::cout<<"INPUT "<<i<<" | "<<mic::utf8(inputs[i].name)<<" | "<<mic::utf8(inputs[i].id)<<"\n";
            for(size_t i=0;i<outputs.size();++i) std::cout<<"OUTPUT "<<i<<" | "<<mic::utf8(outputs[i].name)<<" | "<<mic::utf8(outputs[i].id)<<"\n";
            return 0;
        }
        const bool effects=argc>=5 && std::string(argv[1])=="--smoke-effects";
        const bool phrases=argc>=5 && std::string(argv[1])=="--smoke-phrases";
        if(argc<5 || (std::string(argv[1])!="--smoke" && !effects && !phrases)) {
            std::cerr<<"Usage: mic_check --list | --self-test | --smoke INPUT_INDEX OUTPUT_INDEX_OR_TAG SECONDS [VERSION] [BUFFER_MS] | --tag-reconnect INPUT_INDEX | --persistent-tag INPUT_INDEX | --receive CAPTURE_INDEX SECONDS | --bench-afx INPUT.pcmq SECONDS CUDA_GRAPHS OUTPUT.csv | --record-pair RAW_CAPTURE_INDEX PROCESSED_CAPTURE_INDEX NEW_DIRECTORY | --record-routes RAW_CAPTURE CABLE_CAPTURE BROADCAST_CAPTURE CABLE_RENDER NEW_DIRECTORY | --probe-cable CABLE_RENDER CABLE_CAPTURE NEW_DIRECTORY\n"; return 2;
        }
        const bool tag=std::string(argv[3])=="TAG";
        int input=std::stoi(argv[2]), output=tag?-1:std::stoi(argv[3]), seconds=std::stoi(argv[4]);
        require(input>=0 && static_cast<size_t>(input)<inputs.size(),"input index");
        require(tag || (output>=0 && static_cast<size_t>(output)<outputs.size()),"output index");
        require(seconds>=2 && seconds<=600,"duration 2..600 seconds");
        mic::Config config;
        config.input=inputs[input].id; config.output=tag?L"TAG":outputs[output].id;
        config.tag=tag; config.tagSdk=mic::projectRoot()/L"vendor/tag-2.0.0.1903-demo";
        config.version=argc>5?std::stoi(argv[5]):1;
        if(argc>6) config.bufferMs=static_cast<unsigned>(std::stoi(argv[6]));
        config.sdk=mic::projectRoot()/L"vendor/nvidia-afx-3.0.0";
        Received received; std::jthread receiver;
        if(!tag && outputs[output].name==L"CABLE Input (VB-Audio Virtual Cable)") {
            for(auto& endpoint:inputs) if(endpoint.name==L"CABLE Output (VB-Audio Virtual Cable)")
                receiver=std::jthread([&received,id=endpoint.id](std::stop_token token){receive(token,id,received);});
        }
        mic::Engine engine; engine.start(config);
        if(tag) {
            bool rejected=false;
            try {mic::Engine duplicate; duplicate.start(config);} catch(const std::exception& error) {
                rejected=std::string(error.what()).find("TAG is already running")!=std::string::npos;
            }
            require(rejected,"Concurrent TAG host must be rejected");
            for(int i=0;i<100 && !receiver.joinable();++i) {
                require(engine.running(),mic::utf8(engine.status()).c_str());
                for(const auto& endpoint:mic::devices(true)) if(endpoint.name.find(L"Thin Audio Gateway")!=std::wstring::npos) {
                    receiver=std::jthread([&received,id=endpoint.id](std::stop_token token){receive(token,id,received);}); break;
                }
                if(!receiver.joinable()) std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            require(receiver.joinable(),"TAG endpoint did not appear");
        }
        std::atomic<unsigned> held=0;
        std::jthread sampler;
        if(effects || phrases) sampler=std::jthread([&](std::stop_token stop){while(!stop.stop_requested()){
            auto epoch=engine.effectEpoch.load();engine.heldSample=mic::packHeld(GetTickCount64(),epoch,held.load());
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }});
        std::cout<<"Input: "<<mic::utf8(inputs[input].name)<<"\nOutput: "<<(tag?"TAG":mic::utf8(outputs[output].name))<<"\n";
        for(int i=0;i<seconds;++i) {
            if(effects) held=static_cast<unsigned>(i%4);
            if(phrases){
                held=(i==1||i==2||i==12)?4:(i==7||i==8)?8:0;
                if(i==13)engine.muted=true;
            }
            std::this_thread::sleep_for(std::chrono::seconds(1));
            if(!engine.running()) throw std::runtime_error(mic::utf8(engine.status()));
            if(phrases){
                if(i==1||i==2||i==12)require(engine.stats.phraseState==1,"Slow recording failed");
                if(i==3)require(engine.stats.phraseState==3,"Slow playback failed");
                if(i==6||i==11||i==13)require(engine.stats.phraseState==0,"Phrase did not finish/cancel");
                if(i==7||i==8)require(engine.stats.phraseState==2,"Fast recording failed");
                if(i==9)require(engine.stats.phraseState==4,"Fast playback failed");
            }
            if(effects && engine.stats.outputActive && !engine.muted) {
                require(engine.stats.boostActive==((held&1)!=0),"Live boost activation mismatch");
                require(engine.stats.pitchActive==((held&2)!=0),"Live pitch activation mismatch");
            }
            // Exercise live intensity and mute transitions without touching device settings.
            if(!phrases && i==seconds/3) engine.intensity=0.8f;
            if(!phrases && i==seconds/2) engine.muted=true;
            if(!phrases && i==seconds/2+1) {
                require(engine.stats.outputPeak==0,"Muted output meter must show silence");
                engine.muted=false; engine.intensity=1;
            }
        }
        if(sampler.joinable()){sampler.request_stop();sampler.join();engine.releaseEffects();}
        if(receiver.joinable()) {
            receiver.request_stop(); receiver.join();
            require(received.error.empty(),received.error.c_str()); require(received.frames>mic::rate,"No audio received at virtual microphone");
            std::cout<<"Virtual microphone received_frames="<<received.frames<<" peak="<<received.peak<<" (not recorded)\n";
        }
        engine.stop();
        auto& s=engine.stats;
        std::cout<<"frames="<<s.processed<<" last_ms="<<s.processMs<<" max_ms="<<s.maxProcessMs
            <<" underruns="<<s.underruns<<" drops="<<s.drops<<" capture_discontinuities="<<s.discontinuities
            <<" input_period_ms="<<s.inputPeriodMs<<" output_period_ms="<<s.outputPeriodMs
            <<" queue_ms="<<s.outputQueue/48.0<<" drift_ppm="<<s.driftPpm<<" reconfigure_ms="<<s.reconfigureMs<<"\n";
        if(tag) std::cout<<"TAG_gaps="<<s.tagDriverGaps<<" late_ticks="<<s.tagLateTicks<<" run_max_ms="<<s.maxRunMs<<" reset_max_ms="<<s.maxResetMs<<"\n";
        if(effects) std::cout<<"pitch_max_ms="<<s.pitchMaxMs<<" pitch_delay_ms="<<s.pitchDelayMs<<"\n";
        require(s.processed>100,"Not enough processed audio");
        require(s.underruns==0 && s.drops==0,"Audio gaps detected; increase the queue reserve or reduce GPU load");
        require(!tag || s.tagDriverGaps==0,"TAG driver reported gaps");
        std::cout<<"PASS: real capture -> NVIDIA -> selected output\n";
        return 0;
    } catch(const std::exception& e) { std::cerr<<"ERROR: "<<e.what()<<"\n"; return 1; }
}
