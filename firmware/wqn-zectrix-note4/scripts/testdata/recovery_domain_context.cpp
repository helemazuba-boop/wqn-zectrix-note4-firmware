@@BRIDGE@@
#include <cstdlib>
#include <openssl/evp.h>
#include "runtime/storage_evidence.h"
#include "runtime/storage_schema.h"
#include "mbedtls/sha256.h"
std::string scenario;
bool owner=true,mounted=true,temp_lease=false,pack_lease=false;
bool measuring=false;
unsigned standard_allocations=0,wipes=0,nonzero_secret_reads=0;
wqn::StorageRecoveryDomainContext* active_output=nullptr;
struct PortAllocations {bool saved=measuring;PortAllocations(){measuring=false;}~PortAllocations(){measuring=saved;}};
void CheckDestination(const void* pointer,size_t size){
 if(!active_output||!pointer)return;
 const auto a=reinterpret_cast<uintptr_t>(active_output),b=reinterpret_cast<uintptr_t>(pointer);
 check(b+size<=a||a+sizeof(*active_output)<=b,"SDK destinations do not point into caller/PSRAM output");
}
bool HashFault(){return scenario=="sha-error";}
void ObserveWiped(const char* bytes,size_t size){
 ++wipes;check(std::all_of(bytes,bytes+size,[](char c){return c==0;}),"actual secret wipe before destructor return");
}
bool esp_spiffs_mounted(const char* label){check(label&&std::strcmp(label,"storage")==0,"fixed mount label");return mounted;}
namespace wqn::services {bool IsStorageServiceTask(){return owner;}}
namespace wqn::runtime {
bool HasActiveStorageTempFileLease(){return temp_lease;}
bool HasActivePackStreamPath(){return pack_lease;}
}
namespace wqn {
@@HANDLE@@
constexpr const char* WQN_NVS_NAMESPACE="wqn";
constexpr const char* WQN_NVS_ACCESS_TOKEN_KEY="access_token";
constexpr const char* kDefaultWordDeckKey="word_deck";
constexpr const char* kDeckScopeGenKey="word_deck_gen";
constexpr const char* kDeckScopeMarkerKey="word_deck_chg";
constexpr size_t kAccessTokenLength=64;
@@DECK_VALIDATOR@@
@@INSPECT@@
}
int main(int argc,char** argv){
 if(argc!=14)return 2;
 scenario=argv[1];std::ifstream input(argv[2],std::ios::binary);
 if(!input.read(reinterpret_cast<char*>(original.data()),original.size())||input.peek()!=EOF)return 2;
 reset();
 if(scenario!="normal"){
  const auto e=scenario=="preservation"?wqn::runtime::EnterStorageEvidenceBootPreservation():wqn::runtime::EnterStorageEvidenceBootRecovery(ESP_FAIL,scenario=="future-schema"?4:3);
  if(e!=ESP_OK)return 2;
 }
 owner=scenario!="non-owner";mounted=scenario!="unmounted";temp_lease=scenario=="temp-lease";pack_lease=scenario=="pack-lease";
 if(scenario=="lookup-default")lookup_fault="word_deck";
 if(scenario=="read-default")read_fault="word_deck";
 if(scenario=="gone-default")disappeared="word_deck";
 if(scenario=="lookup-token")lookup_fault="access_token";
 if(scenario=="read-token")read_fault="access_token";
 if(scenario=="gone-token")disappeared="access_token";
 if(scenario=="unrelated-wifi")read_fault="wifi_ssid";
 auto output=std::make_unique<wqn::StorageRecoveryDomainContext>();active_output=output.get();
 const bool word=std::atoi(argv[3])!=0;const int expected=std::atoi(argv[4]);
 measuring=true;const int error=wqn::InspectStorageRecoveryDomainContextOnOwner(word,output.get());measuring=false;
 check(error==expected&&output->error==error,"exact typed/absence/I/O result");
 check(standard_allocations==0,"application context reader performs no standard C++ allocation");
 check(handles.empty()&&readwrite_opens==0&&sets==0&&erases==0&&commits==0,"closed readonly handles and no NVS mutations");
 check(partition->bytes==original&&partition->writes==0&&partition->erases==0,"actual SDK NVS image byte preservation");
 check(output->word_scope_requested==word,"observed domain selector retained");
 if(expected==ESP_OK){
  check(output->read_complete,"complete observation");
  check(output->pairing_binding_found==(std::atoi(argv[5])!=0),"pairing presence distinct from absence");
  check(output->default_deck_found==(std::atoi(argv[6])!=0),"default-deck presence distinct from empty all scope");
  check(output->namespace_found==(std::atoi(argv[8])!=0),"namespace absence is observed explicitly");
  check(std::strcmp(output->default_deck.data(),argv[9])==0,"complete default scope bytes preserved");
  check(output->scope_generation_found==(std::atoi(argv[10])!=0)&&output->scope_generation==std::strtoull(argv[11],nullptr,10),"full stored generation and absence preserved");
  check(output->pending_marker_found==(std::atoi(argv[12])!=0)&&output->pending_marker_bytes==std::strtoull(argv[13],nullptr,10),"empty/present pending marker distinguished from absence");
  if(output->pairing_binding_found){
   static const char hex[]="0123456789abcdef";char value[65]={};
   for(size_t i=0;i<32;++i){value[2*i]=hex[output->pairing_binding[i]>>4];value[2*i+1]=hex[output->pairing_binding[i]&15];}
   check(std::strcmp(value,argv[7])==0,"independent expected pairing hash");
  }
  std::printf("OBS default=%s generation_found=%d generation=%llu marker=%d marker_bytes=%u namespace=%d\n",output->default_deck.data(),output->scope_generation_found,static_cast<unsigned long long>(output->scope_generation),output->pending_marker_found,static_cast<unsigned>(output->pending_marker_bytes),output->namespace_found);
 }else{
  check(!output->read_complete&&!output->pairing_binding_found&&std::all_of(output->pairing_binding.begin(),output->pairing_binding.end(),[](uint8_t n){return n==0;}),"failed observation has no consumable actor binding");
 }
 if(scenario=="normal"||scenario=="non-owner"||scenario=="preservation"||scenario=="future-schema"||scenario=="unmounted"||scenario=="temp-lease"||scenario=="pack-lease")check(opens==0,"invalid admission does not open NVS");
 if(nonzero_secret_reads)check(wipes==1,"loaded token cleared exactly once");
 std::printf("Recovery domain context: %u checks, %u failures; actual SDK NVS/read-only/token wipe; NOT HIL\n",checks,failures);
 return failures?1:0;
}
