// NivelPlugin - Interfaz exacta de la imagen final
// Carlos O. Figueroa G. 2026 - Onda solida uniforme, ES|EN, status dinamico
#include <juce_audio_utils/juce_audio_utils.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

namespace {
constexpr int64_t kMaxCaptureSamples = 48000LL * 300LL;
constexpr int kMaxSections = 1024;
constexpr int kMaxUndoSteps = 100;
constexpr float kSilenceFloor = 1.0e-4f;
constexpr int64_t kNoPlayhead = std::numeric_limits<int64_t>::min();
juce::String T(const char* s){ return juce::String::fromUTF8(s); }
struct GainMap { int count=0; int64_t length=0; int64_t minLen=0; int64_t start[kMaxSections]{}; float gain[kMaxSections]{}; };
inline float gainAt(const GainMap& m,int64_t t,int64_t fade) noexcept {
  if(m.count<=0||t<0||t>=m.length) return 1.0f;
  int lo=0,hi=m.count-1; while(lo<hi){int mid=(lo+hi+1)/2; if(m.start[mid]<=t) lo=mid; else hi=mid-1;}
  float g=m.gain[lo]; if(fade>1){ int64_t half=fade/2;
    if(lo>0){int64_t d=t-(m.start[lo]-half); if(d>=0&&d<fade){float f=((float)d+0.5f)/(float)fade; return m.gain[lo-1]+(g-m.gain[lo-1])*f;}}
    if(lo+1<m.count){int64_t d=t-(m.start[lo+1]-half); if(d>=0&&d<fade){float f=((float)d+0.5f)/(float)fade; return g+(m.gain[lo+1]-g)*f;}}
  } return g;
}
}

class NivelPluginEditor;
class NivelLookAndFeel : public juce::LookAndFeel_V4 {
public:
  NivelLookAndFeel(){ setColour(juce::TextButton::buttonColourId, juce::Colour(0xff2a2e33)); setColour(juce::TextButton::textColourOffId, juce::Colours::white); }
  void drawButtonBackground(juce::Graphics& g, juce::Button& b, const juce::Colour&, bool, bool) override {
    auto r=b.getLocalBounds().toFloat(); bool isCap=b.getButtonText().contains("Captur")||b.getButtonText().contains("Grabando")||b.getButtonText().contains("Armado")||b.getButtonText().contains("Recording")||b.getButtonText().contains("Armed");
    g.setColour(isCap?juce::Colour(0xffe23b3b):juce::Colour(0xff2a2e33)); g.fillRoundedRectangle(r,10.0f);
  }
  void drawButtonText(juce::Graphics& g, juce::TextButton& b, bool, bool) override { g.setFont(juce::Font(15.0f,juce::Font::bold)); g.setColour(juce::Colours::white); g.drawText(b.getButtonText(),b.getLocalBounds(),juce::Justification::centred,false); }
  void drawLinearSlider(juce::Graphics& g,int x,int y,int w,int h,float pos,float, float, juce::Slider::SliderStyle, juce::Slider&) override {
    float cy=(float)y+(float)h*0.5f; g.setColour(juce::Colour(0xff5a6a8a)); g.fillRoundedRectangle((float)x,cy-2.0f,(float)w,4.0f,2.0f);
    float tx=(float)x+pos*(float)w; g.setColour(juce::Colour(0xffa8bdd0)); g.fillRoundedRectangle(tx-7.0f,cy-10.0f,14.0f,20.0f,3.0f); g.setColour(juce::Colour(0xff2a2e33)); g.drawLine(tx,cy-8.0f,tx,cy+8.0f,1.0f);
  }
};

class NivelPluginProcessor : public juce::AudioProcessor {
public:
  NivelPluginProcessor(): AudioProcessor(BusesProperties().withInput("Input",juce::AudioChannelSet::mono(),true).withOutput("Output",juce::AudioChannelSet::mono(),true)), apvts(*this,nullptr,"STATE",createLayout()){
    capture.assign((size_t)kMaxCaptureSamples,0.0f);
    targetParam=apvts.getRawParameterValue("target"); fadeParam=apvts.getRawParameterValue("fade"); threshParam=apvts.getRawParameterValue("silthresh"); autoStopParam=apvts.getRawParameterValue("autostop");
  }
  static juce::AudioProcessorValueTreeState::ParameterLayout createLayout(){
    using namespace juce; AudioProcessorValueTreeState::ParameterLayout l;
    l.add(std::make_unique<AudioParameterFloat>(ParameterID{"target",1},"Nivel Objetivo",NormalisableRange<float>(-60.0f,0.0f,0.1f),-14.0f,AudioParameterFloatAttributes().withLabel("LUFS")));
    l.add(std::make_unique<AudioParameterFloat>(ParameterID{"fade",1},"Crossfade",NormalisableRange<float>(0.0f,50.0f,0.1f),12.0f,AudioParameterFloatAttributes().withLabel("ms")));
    l.add(std::make_unique<AudioParameterBool>(ParameterID{"zerocross",1},"Cortes en cruce por cero",true));
    l.add(std::make_unique<AudioParameterFloat>(ParameterID{"silthresh",1},"Umbral de silencio",NormalisableRange<float>(-90.0f,-10.0f,1.0f),-42.0f,AudioParameterFloatAttributes().withLabel("dB")));
    l.add(std::make_unique<AudioParameterFloat>(ParameterID{"minsil",1},"Sensibilidad",NormalisableRange<float>(0.0f,100.0f,1.0f),58.0f,AudioParameterFloatAttributes().withLabel("%")));
    l.add(std::make_unique<AudioParameterBool>(ParameterID{"apply",1},"Aplicar ganancia",true));
    l.add(std::make_unique<AudioParameterBool>(ParameterID{"autostop",1},"Detener captura al parar",true));
    return l;
  }
  void prepareToPlay(double sr,int) override { currentSR.store(sr); double csr=captureSR.load(); if(csr>0.0&&std::abs(csr-sr)>0.5) clearAll(); }
  void releaseResources() override {}
  bool isBusesLayoutSupported(const BusesLayout& l) const override { return l.getMainInputChannelSet()==juce::AudioChannelSet::mono()&&l.getMainOutputChannelSet()==juce::AudioChannelSet::mono(); }
  void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override {
    juce::ScopedNoDenormals nd; int n=buffer.getNumSamples(); if(buffer.getNumChannels()<1||n<=0) return;
    for(int ch=1;ch<buffer.getNumChannels();++ch) buffer.clear(ch,0,n); float* data=buffer.getWritePointer(0);
    int64_t hostPos=0; bool havePos=false,playing=false;
    if(auto* ph=getPlayHead()){ auto o=ph->getPosition(); if(o.hasValue()){ auto& inf=*o; playing=inf.getIsPlaying(); auto t=inf.getTimeInSamples(); if(t.hasValue()){hostPos=*t; havePos=true;}}}
    hostPlaying.store(playing); playheadIdx.store((havePos&&hasStart.load())?hostPos-captureStartHost.load():kNoPlayhead);
    if(captureArmed.load()){
      if(havePos&&playing){ if(!hasStart.load()){captureStartHost.store(hostPos); hasStart.store(true);} if(!capturing.load()) capturing.store(true); int64_t idx=hostPos-captureStartHost.load(); if(idx<0) return; for(int i=0;i<n;++i){int64_t j=idx+i; if(j>=0&&j<kMaxCaptureSamples) capture[(size_t)j]=data[i];} int64_t end=std::min<int64_t>(idx+n,kMaxCaptureSamples); if(end>captureLen.load()) captureLen.store(end); if(idx+n>=kMaxCaptureSamples){capturing.store(false); captureArmed.store(false);} return; }
      else if(havePos&&!playing&&capturing.load()&&autoStopParam->load()>0.5f){capturing.store(false); captureArmed.store(false); ++revision; return;}
      else if(!havePos){int64_t idx=seqPos.load(); seqPos.store(idx+n); for(int i=0;i<n;++i){int64_t j=idx+i; if(j>=0&&j<kMaxCaptureSamples) capture[(size_t)j]=data[i];} int64_t end=std::min<int64_t>(idx+n,kMaxCaptureSamples); if(end>captureLen.load()) captureLen.store(end); capturing.store(true); return;}
      return;
    }
    if(!havePos||!playing||!hasStart.load()) return;
    uint32_t v=mapVersion.load(std::memory_order_acquire); if(v!=cachedVersion){ juce::SpinLock::ScopedTryLockType lk(mapLock); if(lk.isLocked()){cachedMap=sharedMap; cachedVersion=v;}}
    if(cachedMap.count<=0) return; int64_t base=hostPos-captureStartHost.load(); if(base+n<=0||base>=cachedMap.length) return;
    int64_t fade=std::min<int64_t>(cachedMap.minLen,(int64_t)std::llround((double)fadeParam->load()*0.001*currentSR.load())); bool useBuf=bufferValid.load(); float* cap=capture.data();
    for(int i=0;i<n;++i){int64_t j=base+i; float g=gainAt(cachedMap,j,fade); if(useBuf&&j>=0&&j<cachedMap.length) data[i]=cap[j]*g; else data[i]*=g;}
  }
  void startCapture(){ if(bufferValid.load()&&captureLen.load()>0){capturing.store(false); captureArmed.store(true); ++revision; return;} capturing.store(false); captureArmed.store(false); captureLen.store(0); hasStart.store(false); seqPos.store(0); cuts.clear(); cutsDirty=false; undoStack.clear(); redoStack.clear(); setGainMap(GainMap(),false); std::fill(capture.begin(),capture.end(),0.0f); captureSR.store(currentSR.load()); bufferValid.store(true); ++revision; captureArmed.store(true); }
  void stopCapture(){capturing.store(false); captureArmed.store(false); ++revision;}
  void clearAll(){capturing.store(false); captureArmed.store(false); captureLen.store(0); hasStart.store(false); seqPos.store(0); cuts.clear(); cutsDirty=false; undoStack.clear(); redoStack.clear(); setGainMap(GainMap(),false); std::fill(capture.begin(),capture.end(),0.0f); bufferValid.store(false); captureSR.store(0.0); ++revision;}
  bool analyze(){ if(!bufferValid.load()) return false; stopCapture(); int64_t len=captureLen.load(); if(len<=0) return false; pushUndo(); for(auto& c:cuts) c=snapToZeroCrossing(c); normaliseCuts(len); std::vector<int64_t> b; b.push_back(0); b.insert(b.end(),cuts.begin(),cuts.end()); b.push_back(len); GainMap m; m.length=len; m.count=(int)b.size()-1; m.minLen=len; double tl=juce::Decibels::decibelsToGain((double)targetParam->load()); for(int k=0;k<m.count;++k){int64_t s=b[(size_t)k],e=b[(size_t)k+1]; float pk=0.0f; for(int64_t j=s;j<e;++j) pk=std::max(pk,std::abs(capture[(size_t)j])); m.start[k]=s; m.gain[k]=(pk>kSilenceFloor)?(float)(tl/(double)pk):1.0f; m.minLen=std::min(m.minLen,e-s);} setGainMap(m,true); cutsDirty=false; ++revision; return true; }
  void autoSplit(){ if(!bufferValid.load()) return; stopCapture(); int64_t len=captureLen.load(); double sr=currentSR.load(); int64_t win=std::max<int64_t>(16,(int64_t)(0.020*sr)); int64_t hop=std::max<int64_t>(8,win/2); if(len<win*4) return; pushUndo(); float thr=(float)juce::Decibels::decibelsToGain((double)threshParam->load()); int minRun=std::max(1,(int)std::llround(150.0*0.001*sr/(double)hop)); std::vector<float> env; for(int64_t p=0;p+win<=len;p+=hop){double acc=0; for(int64_t j=p;j<p+win;++j){double x=(double)capture[(size_t)j]; acc+=x*x;} env.push_back((float)std::sqrt(acc/(double)win));} std::vector<int64_t> found; int rs=-1; for(size_t i=0;i<=env.size();++i){bool sil=(i<env.size())&&env[i]<thr; if(sil){if(rs<0) rs=(int)i;} else if(rs>=0){int re=(int)i-1; if(re-rs+1>=minRun&&rs>0&&i<env.size()) found.push_back((int64_t)((rs+re)/2)*hop+win/2); rs=-1;}} cuts=std::move(found); for(auto& c:cuts) c=snapToZeroCrossing(c); normaliseCuts(len); cutsDirty=true; ++revision; }
  void addCut(int64_t p){ int64_t len=captureLen.load(); if(p<=0||p>=len||(int)cuts.size()>=kMaxSections-1) return; pushUndo(); cuts.push_back(p); std::sort(cuts.begin(),cuts.end()); cutsDirty=true; ++revision; }
  void removeCut(int i){ if(i<0||i>=(int)cuts.size()) return; pushUndo(); cuts.erase(cuts.begin()+i); cutsDirty=true; ++revision; }
  void beginEdit(){pushUndo();}
  void moveCut(int i,int64_t p){ if(i<0||i>=(int)cuts.size()) return; int64_t len=captureLen.load(); int64_t lo=(i>0?cuts[(size_t)i-1]:0)+1; int64_t hi=(i+1<(int)cuts.size()?cuts[(size_t)i+1]:len)-1; if(hi<lo) return; cuts[(size_t)i]=juce::jlimit(lo,hi,p); cutsDirty=true; ++revision; }
  void snapCut(int i){ if(i<0||i>=(int)cuts.size()) return; int64_t len=captureLen.load(); int64_t lo=(i>0?cuts[(size_t)i-1]:0)+1; int64_t hi=(i+1<(int)cuts.size()?cuts[(size_t)i+1]:len)-1; if(hi<lo) return; cuts[(size_t)i]=juce::jlimit(lo,hi,snapToZeroCrossing(cuts[(size_t)i])); ++revision; }
  bool canUndo() const noexcept {return !undoStack.empty();} bool canRedo() const noexcept {return !redoStack.empty();}
  void undo(){ if(undoStack.empty()) return; redoStack.push_back(makeSnapshot()); auto s=undoStack.back(); undoStack.pop_back(); restoreSnapshot(s); }
  void redo(){ if(redoStack.empty()) return; undoStack.push_back(makeSnapshot()); auto s=redoStack.back(); redoStack.pop_back(); restoreSnapshot(s); }
  const std::vector<float>& getCapture() const noexcept {return capture;} int64_t getCaptureLength() const noexcept {return captureLen.load();}
  bool isCapturing() const noexcept {return capturing.load();} bool isArmed() const noexcept {return captureArmed.load();}
  bool isBufferValid() const noexcept {return bufferValid.load();} bool isAnalyzed() const noexcept {return analyzed.load();}
  bool areCutsDirty() const noexcept {return cutsDirty;} bool isHostPlaying() const noexcept {return hostPlaying.load();}
  int64_t getPlayheadIndex() const noexcept {return playheadIdx.load();} uint32_t getRevision() const noexcept {return revision.load();}
  double getSampleRate() const noexcept {return currentSR.load();} std::vector<int64_t> getCuts() const {return cuts;}
  GainMap getGainMapCopy() const { juce::SpinLock::ScopedLockType lk(mapLock); return sharedMap; }
  float getPeakDb() const { float pk=0.0f; int64_t len=captureLen.load(); for(int64_t i=0;i<len;++i) pk=std::max(pk,std::abs(capture[(size_t)i])); if(pk<=0.0f) return -120.0f; return (float)juce::Decibels::gainToDecibels((double)pk); }
  juce::AudioProcessorEditor* createEditor() override; bool hasEditor() const override {return true;}
  const juce::String getName() const override {return "NivelPlugin";} bool acceptsMidi() const override {return false;} bool producesMidi() const override {return false;} bool isMidiEffect() const override {return false;}
  double getTailLengthSeconds() const override {return 0.0;} int getNumPrograms() override {return 1;} int getCurrentProgram() override {return 0;} void setCurrentProgram(int) override {}
  const juce::String getProgramName(int) override {return {};} void changeProgramName(int,const juce::String&) override {}
  void getStateInformation(juce::MemoryBlock& dest) override { auto st=apvts.copyState(); if(analyzed.load()){ auto m=getGainMapCopy(); juce::String s; for(int k=0;k<m.count;++k) s<<juce::String((juce::int64)m.start[k])<<":"<<juce::String((double)m.gain[k],9)<<";"; st.setProperty("gmap",s,nullptr); st.setProperty("glen",(juce::int64)m.length,nullptr); st.setProperty("cstart",(juce::int64)captureStartHost.load(),nullptr); st.setProperty("csr",captureSR.load(),nullptr);} if(auto xml=st.createXml()) copyXmlToBinary(*xml,dest); }
  void setStateInformation(const void* d,int sz) override { std::unique_ptr<juce::XmlElement> xml(getXmlFromBinary(d,sz)); if(xml==nullptr||!xml->hasTagName(apvts.state.getType())) return; auto vt=juce::ValueTree::fromXml(*xml); apvts.replaceState(vt); juce::String s=vt.getProperty("gmap").toString(); if(s.isEmpty()) return; GainMap m; m.length=(int64_t)(juce::int64)vt.getProperty("glen",0); for(auto& tok:juce::StringArray::fromTokens(s,";","")){ auto kv=juce::StringArray::fromTokens(tok,":",""); if(kv.size()==2&&m.count<kMaxSections){m.start[m.count]=(int64_t)kv[0].getLargeIntValue(); m.gain[m.count]=(float)kv[1].getDoubleValue(); ++m.count;}} if(m.count<=0||m.length<=0) return; m.minLen=m.length; for(int k=0;k<m.count;++k){int64_t e=(k+1<m.count)?m.start[k+1]:m.length; m.minLen=std::min(m.minLen,e-m.start[k]);} capturing.store(false); captureArmed.store(false); captureLen.store(m.length); captureStartHost.store((int64_t)(juce::int64)vt.getProperty("cstart",0)); hasStart.store(true); captureSR.store((double)vt.getProperty("csr",0.0)); bufferValid.store(false); cuts.clear(); for(int k=1;k<m.count;++k) cuts.push_back(m.start[k]); undoStack.clear(); redoStack.clear(); setGainMap(m,true); cutsDirty=false; ++revision; }
  juce::AudioProcessorValueTreeState apvts;
private:
  struct Snapshot{ std::vector<int64_t> cuts; GainMap map; bool analyzed=false; bool dirty=false; };
  Snapshot makeSnapshot() const { Snapshot s; s.cuts=cuts; s.map=getGainMapCopy(); s.analyzed=analyzed.load(); s.dirty=cutsDirty; return s; }
  void pushUndo(){ undoStack.push_back(makeSnapshot()); if((int)undoStack.size()>kMaxUndoSteps) undoStack.erase(undoStack.begin()); redoStack.clear(); }
  void restoreSnapshot(const Snapshot& s){ cuts=s.cuts; setGainMap(s.map,s.analyzed); cutsDirty=s.dirty; ++revision; }
  void setGainMap(const GainMap& m,bool a){ { juce::SpinLock::ScopedLockType lk(mapLock); sharedMap=m; mapVersion.fetch_add(1,std::memory_order_release);} analyzed.store(a); }
  int64_t snapToZeroCrossing(int64_t idx) const { int64_t len=captureLen.load(); int64_t win=std::max<int64_t>(1,(int64_t)(0.010*currentSR.load())); const float* c=capture.data(); auto cr=[c,len](int64_t i){ if(i<0||i+1>=len) return false; return (c[i]<=0.0f&&c[i+1]>0.0f)||(c[i]>=0.0f&&c[i+1]<0.0f); }; for(int64_t d=0;d<=win;++d){ if(cr(idx+d)) return idx+d+1; if(cr(idx-d)) return idx-d+1; } return idx; }
  void normaliseCuts(int64_t len){ int64_t mg=std::max<int64_t>(1,(int64_t)(0.010*currentSR.load())); std::sort(cuts.begin(),cuts.end()); std::vector<int64_t> out; int64_t last=0; for(auto c:cuts){ if(c-last>=mg&&len-c>=mg&&(int)out.size()<kMaxSections-1){out.push_back(c); last=c;}} cuts=std::move(out); }
  std::vector<float> capture; std::vector<int64_t> cuts; bool cutsDirty=false; std::vector<Snapshot> undoStack,redoStack;
  std::atomic<bool> capturing{false},captureArmed{false},bufferValid{false},analyzed{false},hasStart{false},hostPlaying{false};
  std::atomic<int64_t> captureLen{0},captureStartHost{0},seqPos{0},playheadIdx{kNoPlayhead};
  std::atomic<double> currentSR{48000.0},captureSR{0.0}; std::atomic<uint32_t> revision{0},mapVersion{0}; mutable juce::SpinLock mapLock;
  GainMap sharedMap,cachedMap; uint32_t cachedVersion=0;
  std::atomic<float>* targetParam=nullptr,*fadeParam=nullptr,*threshParam=nullptr,*minSilParam=nullptr,*autoStopParam=nullptr;
  JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(NivelPluginProcessor)
};

// ---- ONDA: color solido uniforme arriba y abajo, sin degradado, sin parte opaca ----
class WaveformView : public juce::Component, private juce::Timer, private juce::ScrollBar::Listener {
public:
  explicit WaveformView(NivelPluginProcessor& p): proc(p){ viewSpan=proc.getSampleRate()*2.0; addAndMakeVisible(scrollBar); scrollBar.setAutoHide(false); scrollBar.addListener(this); startTimerHz(30); }
  ~WaveformView() override { stopTimer(); scrollBar.removeListener(this); }
  void zoomIn(){ zoomBy(0.5, viewStart+viewSpan*0.5); } void zoomOut(){ zoomBy(2.0, viewStart+viewSpan*0.5); }
  void fitView(){ viewStart=0.0; viewSpan=std::max((double)proc.getCaptureLength(), proc.getSampleRate()*2.0); cacheDirty=true; updateScrollBar(); }
  void paint(juce::Graphics& g) override {
    g.setColour(juce::Colour(0xff1a1e2e)); g.fillAll();
    auto bounds=getLocalBounds(); bounds.removeFromBottom(14); auto area=bounds;
    int64_t len=proc.getCaptureLength(); bool valid=proc.isBufferValid();
    if(len>0&&valid&&area.getWidth()>0&&area.getHeight()>0){ if(cacheDirty||cache.getWidth()!=area.getWidth()||cache.getHeight()!=area.getHeight()) rebuildCache(area.getWidth(),area.getHeight()); g.drawImageAt(cache,area.getX(),area.getY()); }
    else { g.setColour(juce::Colour(0xff7d8794)); g.setFont(15.0f); g.drawText(len<=0?T("Pulsa Capturar Audio y reproduce la pista en el DAW"):T("Audio original no guardado: se conservan cortes y ganancias"),area,juce::Justification::centred); }
    if(len>0){ auto cuts=proc.getCuts(); bool show=proc.isAnalyzed()&&!proc.areCutsDirty(); auto map=proc.getGainMapCopy();
      for(size_t i=0;i<cuts.size();++i){ float x=(float)((double)(cuts[i]-viewStart)/viewSpan*area.getWidth()); if(x<0||x>area.getWidth()) continue; g.setColour(juce::Colour(0xfff59e4d)); g.drawLine(x,(float)area.getY(),x,(float)area.getBottom(),2.0f); }
      if(show){ for(int k=0;k<map.count;++k){ float x=(float)((double)(map.start[k]-viewStart)/viewSpan*area.getWidth()); if(x<0||x>area.getWidth()) continue; float db=(float)juce::Decibels::gainToDecibels(map.gain[k]); juce::String t=(db>=0?"+":"")+juce::String(db,1)+" dB"; g.setFont(juce::Font(12.0f,juce::Font::bold)); g.setColour(juce::Colour(0xff2a2e33)); g.fillRoundedRectangle(x-2, (float)area.getY()+6, 62, 20, 4); g.setColour(juce::Colour(0xfff59e4d)); g.drawText(t, (int)x, area.getY()+6, 60, 20, juce::Justification::centred); } }
      int64_t ph=proc.getPlayheadIndex(); if(ph>=0){ float x=(float)((double)(ph-viewStart)/viewSpan*area.getWidth()); if(x>=0&&x<=area.getWidth()){ g.setColour(juce::Colour(0xffff5555)); g.drawLine(x,(float)area.getY(),x,(float)area.getBottom(),1.5f); } }
    }
  }
  void resized() override { scrollBar.setBounds(getLocalBounds().removeFromBottom(14)); }
  void mouseDown(const juce::MouseEvent& e) override {
    auto area=getLocalBounds(); area.removeFromBottom(14); if(!area.contains(e.getPosition())) return;
    if(e.mods.isRightButtonDown()){ auto cuts=proc.getCuts(); int best=-1; float bd=1e9f; for(int i=0;i<(int)cuts.size();++i){ float x=(float)((double)(cuts[i]-viewStart)/viewSpan*area.getWidth()); float d=std::abs(x-(float)e.x); if(d<bd){bd=d; best=i;}} if(best>=0&&bd<8.0f) proc.removeCut(best); return; }
    if(e.getNumberOfClicks()>=2){ int64_t pos=viewStart+(int64_t)((double)e.x/(double)area.getWidth()*viewSpan); proc.addCut(pos); return; }
    auto cuts=proc.getCuts(); for(int i=0;i<(int)cuts.size();++i){ float x=(float)((double)(cuts[i]-viewStart)/viewSpan*area.getWidth()); if(std::abs(x-(float)e.x)<8.0f){ dragging=i; proc.beginEdit(); break; } }
  }
  void mouseDrag(const juce::MouseEvent& e) override { if(dragging<0) return; auto area=getLocalBounds(); area.removeFromBottom(14); int64_t pos=viewStart+(int64_t)((double)e.x/(double)area.getWidth()*viewSpan); proc.moveCut(dragging,pos); }
  void mouseUp(const juce::MouseEvent&) override { if(dragging>=0){ proc.snapCut(dragging); dragging=-1; } }
  void mouseWheelMove(const juce::MouseEvent& e, const juce::MouseWheelDetails& w) override { if(w.deltaY==0) return; auto area=getLocalBounds(); area.removeFromBottom(14); double centre=viewStart+(double)e.x/(double)area.getWidth()*viewSpan; zoomBy(w.deltaY>0?0.85:1.18, centre); }
  void mouseDoubleClick(const juce::MouseEvent& e) override { auto area=getLocalBounds(); area.removeFromBottom(14); int64_t pos=viewStart+(int64_t)((double)e.x/(double)area.getWidth()*viewSpan); proc.addCut(pos); }
  void scrollBarMoved(juce::ScrollBar* sb, double newRangeStart) override { if(sb==&scrollBar) viewStart=newRangeStart; }
  void timerCallback() override { if(proc.getRevision()!=lastRev){ lastRev=proc.getRevision(); cacheDirty=true; repaint(); } else if(proc.isCapturing()||proc.isHostPlaying()) repaint(); }
private:
  void zoomBy(double f,double centre){ double ns=juce::jlimit(0.05, std::max(0.05,(double)proc.getCaptureLength()), viewSpan*f); double ns0=juce::jlimit(0.0, std::max(0.0,(double)proc.getCaptureLength()-ns), centre-ns*0.5); viewStart=ns0; viewSpan=ns; cacheDirty=true; updateScrollBar(); }
  void updateScrollBar(){ double len=std::max(1.0,(double)proc.getCaptureLength()); scrollBar.setRangeLimits(juce::Range<double>(0.0,len)); scrollBar.setCurrentRange(juce::Range<double>(viewStart, viewStart+viewSpan)); }
  void rebuildCache(int w,int h){
    cache=juce::Image(juce::Image::RGB,w,h,true); juce::Graphics g(cache); g.fillAll(juce::Colour(0xff1a1e2e));
    auto& cap=proc.getCapture(); int64_t len=proc.getCaptureLength(); if(len<=0||cap.empty()){ cacheDirty=false; return; }
    // ONDA SOLIDA UNIFORME: mismo azul arriba y abajo, sin degradado
    float centreY=(float)h*0.5f; float amp=(float)h*0.48f;
    juce::Path wave; bool first=true;
    for(int x=0;x<w;++x){
      double t=viewStart+(double)x/(double)w*viewSpan; if(t<0||t>=len) continue;
      // min/max en ese pixel para que la onda se vea llena
      int64_t i0=(int64_t)t; int64_t i1=std::min<int64_t>(len-1, i0+std::max<int64_t>(1,(int64_t)(viewSpan/w)));
      float mn=1e9f,mx=-1e9f; for(int64_t j=i0;j<=i1;++j){ float v=cap[(size_t)j]; mn=std::min(mn,v); mx=std::max(mx,v); }
      float yTop=centreY-mx*amp; float yBot=centreY-mn*amp;
      if(first){ wave.startNewSubPath((float)x,yTop); first=false; } else wave.lineTo((float)x,yTop);
      // guardamos bottom para cerrar luego
      if(x==w-1){ for(int xx=w-1;xx>=0;--xx){ double tt=viewStart+(double)xx/(double)w*viewSpan; if(tt<0||tt>=len) continue; int64_t a=(int64_t)tt; int64_t b2=std::min<int64_t>(len-1,a+std::max<int64_t>(1,(int64_t)(viewSpan/w))); float mn2=1e9f; for(int64_t j=a;j<=b2;++j) mn2=std::min(mn2,cap[(size_t)j]); wave.lineTo((float)xx, centreY-mn2*amp); } }
      (void)yBot;
    }
    wave.closeSubPath();
    g.setColour(juce::Colour(0xff5aa0d6)); // UN SOLO COLOR, arriba = abajo
    g.fillPath(wave);
    cacheDirty=false;
  }
  NivelPluginProcessor& proc; juce::ScrollBar scrollBar{false}; juce::Image cache; bool cacheDirty=true; double viewStart=0.0, viewSpan=48000.0*2.0; int dragging=-1; uint32_t lastRev=0;
};

class NivelPluginEditor : public juce::AudioProcessorEditor, private juce::Timer {
public:
  explicit NivelPluginEditor(NivelPluginProcessor& p): AudioProcessorEditor(&p), proc(p), wave(p), laf(){
    setLookAndFeel(&laf); setSize(860,620);
    title.setText("NIVEL",juce::dontSendNotification); title.setFont(juce::Font(48.0f,juce::Font::bold)); title.setColour(juce::Label::textColourId,juce::Colours::white); addAndMakeVisible(title);
    version.setText("v1.2.0 • 48kHz • 24-bit",juce::dontSendNotification); version.setFont(juce::Font(14.0f)); version.setColour(juce::Label::textColourId,juce::Colour(0xff9aa0a8)); addAndMakeVisible(version);
    lang.setButtonText("ES | EN"); help.setButtonText("?"); addAndMakeVisible(lang); addAndMakeVisible(help);
    lang.onClick=[this]{ spanish=!spanish; refreshTexts(); };
    help.onClick=[this]{ juce::AlertWindow::showMessageBoxAsync(juce::AlertWindow::InfoIcon, spanish?"Ayuda - NIVEL":"Help - NIVEL", spanish?"1. Pulsa Capturar Audio y reproduce en el DAW\n2. Pulsa Analizar\n3. Doble clic = corte, arrastrar = mover, clic derecho = borrar\n4. Scroll = zoom":"1. Press Capture Audio and play in DAW\n2. Press Analyze\n3. Double-click = cut, drag = move, right-click = delete\n4. Scroll = zoom"); };
    for(auto* b:{&capture,&analyze,&split,&clear,&undo,&redo}) addAndMakeVisible(*b);
    capture.onClick=[this]{ if(proc.isArmed()) proc.stopCapture(); else proc.startCapture(); };
    analyze.onClick=[this]{ proc.analyze(); }; split.onClick=[this]{ proc.autoSplit(); }; clear.onClick=[this]{ proc.clearAll(); };
    undo.onClick=[this]{ proc.undo(); }; redo.onClick=[this]{ proc.redo(); };
    addAndMakeVisible(wave);
    for(auto* s:{&target,&fade,&thresh,&sens}){ s->setSliderStyle(juce::Slider::LinearHorizontal); s->setTextBoxStyle(juce::Slider::NoTextBox,false,0,0); addAndMakeVisible(*s); }
    for(auto* l:{&lTarget,&lTargetV,&lFade,&lFadeV,&lThresh,&lThreshV,&lSens,&lSensV}) addAndMakeVisible(*l);
    for(auto* l:{&lTarget,&lFade,&lThresh,&lSens}){ l->setFont(juce::Font(16.0f)); l->setColour(juce::Label::textColourId,juce::Colours::white); }
    for(auto* l:{&lTargetV,&lFadeV,&lThreshV,&lSensV}){ l->setFont(juce::Font(16.0f,juce::Font::bold)); l->setColour(juce::Label::textColourId,juce::Colours::white); }
    targetAttachment=std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(proc.apvts,"target",target);
    fadeAttachment=std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(proc.apvts,"fade",fade);
    threshAttachment=std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(proc.apvts,"silthresh",thresh);
    sensAttachment=std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(proc.apvts,"minsil",sens);
    zoomOutBtn.setButtonText("Zoom -"); zoomInBtn.setButtonText("Zoom +"); fitBtn.setButtonText("Fit"); addAndMakeVisible(zoomOutBtn); addAndMakeVisible(zoomInBtn); addAndMakeVisible(fitBtn);
    zoomOutBtn.onClick=[this]{ wave.zoomOut(); }; zoomInBtn.onClick=[this]{ wave.zoomIn(); }; fitBtn.onClick=[this]{ wave.fitView(); };
    status.setFont(juce::Font(13.0f)); status.setColour(juce::Label::textColourId,juce::Colour(0xff9aa0a8)); status.setJustificationType(juce::Justification::right); addAndMakeVisible(status);
    refreshTexts(); startTimerHz(10);
  }
  ~NivelPluginEditor() override { stopTimer(); setLookAndFeel(nullptr); }
  void paint(juce::Graphics& g) override { g.fillAll(juce::Colour(0xff17191d)); }
  void resized() override {
    auto b=getLocalBounds().reduced(24,16);
    auto top=b.removeFromTop(56); title.setBounds(top.removeFromLeft(240)); help.setBounds(top.removeFromRight(36)); lang.setBounds(top.removeFromRight(92).reduced(0,8)); version.setBounds(top.removeFromRight(190));
    auto row=b.removeFromTop(46); int bw=(row.getWidth()-5*12)/6; for(auto* btn:{&capture,&analyze,&split,&clear,&undo,&redo}){ btn->setBounds(row.removeFromLeft(bw)); row.removeFromLeft(12); }
    b.removeFromTop(16); wave.setBounds(b.removeFromTop(220)); b.removeFromTop(18);
    auto grid=b.removeFromTop(170); auto left=grid.removeFromLeft(grid.getWidth()/2); auto right=grid; left.removeFromRight(20); right.removeFromLeft(20);
    auto lt=left.removeFromTop(70); lTarget.setBounds(lt.removeFromTop(24)); lTargetV.setBounds(lt.removeFromTop(24)); target.setBounds(lt.removeFromTop(22));
    auto lf=left.removeFromTop(70); lFade.setBounds(lf.removeFromTop(24)); lFadeV.setBounds(lf.removeFromTop(24)); fade.setBounds(lf.removeFromTop(22));
    auto rt=right.removeFromTop(70); lThresh.setBounds(rt.removeFromTop(24)); lThreshV.setBounds(rt.removeFromTop(24)); thresh.setBounds(rt.removeFromTop(22));
    auto rs=right.removeFromTop(70); lSens.setBounds(rs.removeFromTop(24)); lSensV.setBounds(rs.removeFromTop(24)); sens.setBounds(rs.removeFromTop(22));
    b.removeFromTop(10); auto bot=b.removeFromTop(36); zoomOutBtn.setBounds(bot.removeFromLeft(96)); bot.removeFromLeft(8); zoomInBtn.setBounds(bot.removeFromLeft(96)); bot.removeFromLeft(8); fitBtn.setBounds(bot.removeFromLeft(76)); status.setBounds(bot);
  }
  void timerCallback() override {
    // Status dinamico: cambia con cortes, duracion y peak
    double dur=(double)proc.getCaptureLength()/std::max(1.0,proc.getSampleRate());
    float peak=proc.getPeakDb(); int cuts=(int)proc.getCuts().size();
    juce::String s = (spanish?"Processing ":"Processing ") + juce::String(cuts) + (spanish?" cuts • Duracion ":" cuts • Duration ") + juce::String(dur,2) + "s • Peak " + juce::String(peak,1) + " dBFS";
    status.setText(s,juce::dontSendNotification);
    capture.setButtonText(proc.isArmed()?(spanish?"Grabando...":"Recording..."):(spanish?"Capturar Audio":"Capture Audio"));
    lTargetV.setText(juce::String((double)*proc.apvts.getRawParameterValue("target"),1)+" LUFS",juce::dontSendNotification);
    lFadeV.setText(juce::String((double)*proc.apvts.getRawParameterValue("fade"),0)+" ms",juce::dontSendNotification);
    lThreshV.setText(juce::String((double)*proc.apvts.getRawParameterValue("silthresh"),0)+" dB",juce::dontSendNotification);
    lSensV.setText(juce::String((double)*proc.apvts.getRawParameterValue("minsil"),0)+"%",juce::dontSendNotification);
    undo.setEnabled(proc.canUndo()); redo.setEnabled(proc.canRedo());
  }
  void refreshTexts(){
    lang.setButtonText("ES | EN");
    capture.setButtonText(spanish?"Capturar Audio":"Capture Audio");
    analyze.setButtonText(spanish?"Analizar":"Analyze");
    split.setButtonText(spanish?"Dividir Automaticamente":"Split Automatically");
    clear.setButtonText(spanish?"Limpiar":"Clean");
    undo.setButtonText(spanish?"Deshacer":"Undo");
    redo.setButtonText(spanish?"Rehacer":"Redo");
    lTarget.setText(spanish?"Target Level":"Target Level",juce::dontSendNotification);
    lFade.setText(spanish?"Crossfade":"Crossfade",juce::dontSendNotification);
    lThresh.setText(spanish?"Silence Threshold":"Silence Threshold",juce::dontSendNotification);
    lSens.setText(spanish?"Sensitivity":"Sensitivity",juce::dontSendNotification);
    zoomOutBtn.setButtonText("Zoom -"); zoomInBtn.setButtonText("Zoom +"); fitBtn.setButtonText("Fit");
  }
private:
  NivelPluginProcessor& proc; WaveformView wave; NivelLookAndFeel laf; bool spanish=true;
  juce::Label title,version,status,lTarget,lTargetV,lFade,lFadeV,lThresh,lThreshV,lSens,lSensV;
  juce::TextButton lang,help,capture,analyze,split,clear,undo,redo,zoomOutBtn,zoomInBtn,fitBtn;
  juce::Slider target,fade,thresh,sens;
  std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> targetAttachment,fadeAttachment,threshAttachment,sensAttachment;
};
juce::AudioProcessorEditor* NivelPluginProcessor::createEditor(){ return new NivelPluginEditor(*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter(){ return new NivelPluginProcessor(); }
