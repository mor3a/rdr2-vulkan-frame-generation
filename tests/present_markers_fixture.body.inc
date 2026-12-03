// Assertions below run the production queue and PresentMarkersBegin/End.
static unsigned fixtureChecks=0;
static void Require(bool condition,const char* message){
  ++fixtureChecks;
  if(!condition){std::fprintf(stderr,"FAIL production present markers: %s\n",message);std::fflush(stderr);std::exit(1);}
}
static uint32_t LastPresentStart(){
  for(auto i=fixtureMarkers.rbegin();i!=fixtureMarkers.rend();++i)if(i->kind==sl::PCLMarker::ePresentStart)return i->token;
  return 0;
}
static void CheckLadder(uint32_t token){
  const sl::PCLMarker ladder[]={sl::PCLMarker::eSimulationStart,sl::PCLMarker::eSimulationEnd,
    sl::PCLMarker::eRenderSubmitStart,sl::PCLMarker::eRenderSubmitEnd,sl::PCLMarker::ePresentStart,sl::PCLMarker::ePresentEnd};
  unsigned position=0;
  for(const auto& marker:fixtureMarkers)if(marker.token==token){
    Require(position<6,"exactly six markers per presented token");
    Require(marker.kind==ladder[position++],"complete same-token ordered PCL ladder");
  }
  Require(position==6,"all six markers present even without SR input");
}
static uint64_t fixtureSignal=1000,fixtureCommand=2000;
static VkSemaphore fixtureWait{};
static VkPresentInfoKHR FixtureReady(FrameSlot*& slot){
  slot=QBack();if(!slot)slot=QPushNew();Require(slot!=nullptr,"producer obtains queue slot");
  slot->recording=false;slot->submitted=true;slot->haveConstants=true;
  slot->taggedIndex=slot->constantsIndex=slot->index;
  slot->constants.reset=sl::Boolean::eFalse;
  const auto cmd=++fixtureCommand,signal=++fixtureSignal;
  g_association.Record(cmd,slot->index);g_association.Submit(55,{cmd},{},{signal});
  fixtureWait=reinterpret_cast<VkSemaphore>(uintptr_t(signal));
  VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};pi.waitSemaphoreCount=1;pi.pWaitSemaphores=&fixtureWait;return pi;
}
static uint32_t RunPresent(const VkPresentInfoKHR* pi,bool expectedReady,bool active=true){
  const auto previous=LastPresentStart();const bool ready=PresentMarkersBegin(pi,active);
  Require(ready==expectedReady,"FG readiness remains independent of marker publication");
  const auto token=g_presentIndex;
  Require(token>previous && LastPresentStart()==token,"each actual present has its own increasing Reflex PresentStart");
  PresentMarkersEnd(VK_SUCCESS);CheckLadder(token);return token;
}
int RunProductionPresentMarkerFixture(){
  g_nextFrameIndex=7107; // exact IDs at the observed cutscene failure
  FrameSlot* slot=nullptr;
  auto ready=FixtureReady(slot);
  const auto first=RunPresent(&ready,true,false);
  Require(fixtureConstants.size()==1 && fixtureConstants.back().token==first,"ready constants use the presented token");
  Require(fixtureConstants.back().reset==sl::Boolean::eTrue,"first activation seeds clean history");
  const auto written=fixtureConstants.size();
  const auto gap=RunPresent(nullptr,false);
  Require(gap==7108,"reproduces ready 7107 -> no-input 7108 transition");
  Require(fixtureConstants.size()==written,"no fake constants published for no-input present");
  for(int i=0;i<8;++i)RunPresent(nullptr,false);
  Require(fixtureConstants.size()==written,"long cutscene gap never fabricates constants");
  ready=FixtureReady(slot);const auto resumed=RunPresent(&ready,true);
  Require(fixtureConstants.back().token==resumed && fixtureConstants.back().reset==sl::Boolean::eTrue,"resume resets real input history");

  // A worker can still be recording an old token while a fallback is presented.
  FrameSlot* late=QBack();Require(late!=nullptr,"end allocated next producer slot");
  const uint32_t lateIndex=late->index;late->recording=true;
  const auto beforeLate=fixtureConstants.size();const auto fallback=RunPresent(nullptr,false);
  Require(fallback>lateIndex && QFind(lateIndex)!=nullptr,"fallback does not corrupt still-recording producer");
  late=QFind(lateIndex);late->recording=false;late->submitted=true;late->haveConstants=true;
  late->taggedIndex=late->constantsIndex=lateIndex;
  const auto cmd=++fixtureCommand,signal=++fixtureSignal;
  g_association.Record(cmd,lateIndex);g_association.Submit(55,{cmd},{},{signal});
  fixtureWait=reinterpret_cast<VkSemaphore>(uintptr_t(signal));
  VkPresentInfoKHR stale{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};stale.waitSemaphoreCount=1;stale.pWaitSemaphores=&fixtureWait;
  RunPresent(&stale,false);
  Require(fixtureConstants.size()==beforeLate,"late old input never becomes interpolation after newer fallback marker");
  ready=FixtureReady(slot);RunPresent(&ready,true);

  // A constants rejection affects interpolation, not the Reflex marker contract.
  ready=FixtureReady(slot);fixtureRejectConstants=true;RunPresent(&ready,false);fixtureRejectConstants=false;
  ready=FixtureReady(slot);RunPresent(&ready,true);
  Require(fixtureErrors>=1,"fixture reached real SDK constants failure branch");

  // NVIDIA token handles can be recycled while a slot still holds its pointer.
  // The production recovery must replace it with a fresh marker-only token.
  ready=FixtureReady(slot);const auto recycledIndex=slot->index;
  static_cast<FixtureToken*>(slot->tok)->value=recycledIndex+100000;
  const auto beforeRecycle=fixtureConstants.size();
  const auto fresh=RunPresent(&ready,false);
  Require(fresh>recycledIndex,"recycled SDK handle replaced by fresh present token");
  const auto old=QFind(recycledIndex);
  Require(!old || !old->presenting,"recycled old slot not left permanently presenting");
  Require(fixtureConstants.size()==beforeRecycle,"recycled handle never publishes mismatched constants");
  RunPresent(nullptr,false); // retire/prune the old completed producer slot
  ready=FixtureReady(slot);RunPresent(&ready,true);
  std::printf("Production present markers: %u assertions; ready/no-input/resume, 7107->7108, long gap, late recording submission, SDK rejection, recycled handles, same-token ladders: PASS\n",fixtureChecks);
  return 0;
}
}
int main(){return fgvk::RunProductionPresentMarkerFixture();}
