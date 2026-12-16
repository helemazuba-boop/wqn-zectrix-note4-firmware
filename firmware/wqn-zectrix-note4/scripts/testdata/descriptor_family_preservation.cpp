// Inserted after the existing full-store fixture's independent native helpers.
// Every fault touches only files in its automatically removed POSIX test root.
#include "esp_rom_crc.h"
static unsigned family_read_injections=0;
extern "C" {
size_t __real_fread(void*,size_t,size_t,FILE*);
int __real_ferror(FILE*);
int __real_fclose(FILE*);
size_t __wrap_fread(void* data,size_t size,size_t count,FILE* file){
 const auto it=g_family_streams.find(file);const bool selected=it!=g_family_streams.end()&&it->second==g_family_path;
 if(selected&&(g_family_fault=="read"||g_family_fault=="early-zero")){++family_read_injections;if(g_family_fault=="read")errno=EIO;return 0;}
 return __real_fread(data,size,count,file);
}
size_t __wrap___fread_chk(void* data,size_t capacity,size_t size,size_t count,FILE* file){
 if(size&&count>capacity/size)std::abort();
 return __wrap_fread(data,size,count,file);
}
int __wrap_ferror(FILE* file){
 const auto it=g_family_streams.find(file);if(it!=g_family_streams.end()&&it->second==g_family_path&&g_family_fault=="read")return 1;
 return __real_ferror(file);
}
int __wrap_fclose(FILE* file){
 const auto it=g_family_streams.find(file);const bool fail=it!=g_family_streams.end()&&it->second==g_family_path&&g_family_fault=="close";
 g_family_streams.erase(file);const auto error=__real_fclose(file);if(fail){errno=EIO;return EOF;}return error;
}
}
static unsigned family_cases=0;
static void FamilyCheck(bool okay,const char* text){++family_cases;Check(okay,(std::string("family ")+text).c_str());}
static void FamilyHeaderCrc(std::vector<uint8_t>& raw){const auto crc=esp_rom_crc32_le(UINT32_MAX,raw.data(),57)^UINT32_MAX;std::memcpy(raw.data()+57,&crc,4);}
static void FamilyPayloadCrc(std::vector<uint8_t>& raw){const auto crc=esp_rom_crc32_le(UINT32_MAX,raw.data()+61,raw.size()-61)^UINT32_MAX;std::memcpy(raw.data()+12,&crc,4);FamilyHeaderCrc(raw);}
struct FamilyFixture {wqn::LocalWordSessionDescriptor a,b;std::string stem;std::vector<uint8_t> raw;};
static FamilyFixture FamilySetup(bool collision=false){
 g_family_path.clear();g_family_fault.clear();CleanStorage();FamilyFixture f;
 f.a=MakeDescriptor(9901,0,3507,500,1,'a',7);f.b=f.a;
 if(collision)f.b.session.remote.session_id.back()=f.b.session.remote.session_id.back()=='a'?'b':'a';
 f.stem="/wl"+Token(f.a.session.remote.session_id);
 FamilyCheck(wqn::SaveLocalWordSessionDescriptor(f.b)==ESP_OK,"produce real native backup");
 const auto backup=ReadFile(f.stem+".v1");CleanStorage();
 FamilyCheck(wqn::SaveLocalWordSessionDescriptor(f.a)==ESP_OK,"produce real native primary");
 f.raw=ReadFile(f.stem+".v1");WriteFile(f.stem+".bak",backup);return f;
}
static void FamilyHolds(const FamilyFixture& f){
 const auto before=SnapshotStorage();wqn::LocalWordSessionDescriptor loaded;
 FamilyCheck(wqn::LoadLocalWordSessionDescriptor(f.a.session.remote.session_id,&loaded)!=ESP_OK,"unsupported primary cannot authorize backup");
 FamilyCheck(SnapshotStorage()==before,"unsupported load preserves every original byte");
}
static void FamilyCases(){
 for(const auto* error:{"open","read","early-zero","close"}){
  std::printf("CASE family I/O %s\n",error);
  auto f=FamilySetup();const auto before=SnapshotStorage();g_family_path="/storage"+f.stem+".v1";g_family_fault=error;
  const auto before_reads=family_read_injections;
  wqn::LocalWordSessionDescriptor loaded;FamilyCheck(wqn::LoadLocalWordSessionDescriptor(f.a.session.remote.session_id,&loaded)!=ESP_OK,"primary I/O or non-EOF cannot use backup");
  if(std::strcmp(error,"read")==0||std::strcmp(error,"early-zero")==0)FamilyCheck(family_read_injections>before_reads,"actual normal/fortified FILE read fault was injected");
  wqn::LocalDescriptorRetention pins;FamilyCheck(wqn::CollectRetainedLocalSnapshots(&pins)!=ESP_OK,"primary I/O cannot publish retained pin proof");
  g_family_path.clear();g_family_fault.clear();FamilyCheck(SnapshotStorage()==before,"all I/O load and pin originals survive");
  f=FamilySetup(true);const auto mixed_before=SnapshotStorage();g_family_path="/storage"+f.stem+".v1";g_family_fault=error;
  (void)wqn::PruneLocalWordSessionDescriptors(f.a.session.remote.session_id);g_family_path.clear();g_family_fault.clear();
  FamilyCheck(SnapshotStorage()==mixed_before,"unknown active primary survives mixed-SID GC");
 }
 for(const auto* kind:{"future","reserved","magic","bad-total","noncanonical","oversize"}){
  std::printf("CASE family unsupported %s\n",kind);
  auto f=FamilySetup();auto raw=f.raw;
  if(std::strcmp(kind,"future")==0)raw[4]=2;
  if(std::strcmp(kind,"reserved")==0)raw[6]=1;
  if(std::strcmp(kind,"magic")==0)raw[0]^=1;
  if(std::strcmp(kind,"bad-total")==0){uint32_t total=0;std::memcpy(raw.data()+16,&total,4);}
  if(std::strcmp(kind,"noncanonical")==0){raw[61]=2;FamilyPayloadCrc(raw);}
  if(std::strcmp(kind,"oversize")==0)raw.resize(96U*1024U+1,42);
  FamilyHeaderCrc(raw);WriteFile(f.stem+".v1",raw);FamilyHolds(f);
  const auto before=SnapshotStorage();(void)wqn::PruneLocalWordSessionDescriptors("");FamilyCheck(SnapshotStorage()==before,"unknown format or complete unsupported shape survives GC");
  wqn::LocalDescriptorRetention pins;FamilyCheck(wqn::CollectRetainedLocalSnapshots(&pins)!=ESP_OK,"unknown family cannot publish pack-GC pin proof");
 }
 for(const auto* kind:{"missing","header-crc","payload-crc","length","truncated"}){
  std::printf("CASE family recoverable %s\n",kind);
  auto f=FamilySetup();auto raw=f.raw;
  if(std::strcmp(kind,"missing")==0)std::remove((g_storage_root+f.stem+".v1").c_str());
  else{
   if(std::strcmp(kind,"header-crc")==0)raw[57]^=1;
   if(std::strcmp(kind,"payload-crc")==0)raw.back()^=1;
   if(std::strcmp(kind,"length")==0){uint32_t size=raw.size()-60;std::memcpy(raw.data()+8,&size,4);FamilyHeaderCrc(raw);}
   if(std::strcmp(kind,"truncated")==0)raw.resize(30);
   WriteFile(f.stem+".v1",raw);
  }
  const auto before=SnapshotStorage();wqn::LocalWordSessionDescriptor loaded;
  FamilyCheck(wqn::LoadLocalWordSessionDescriptor(f.a.session.remote.session_id,&loaded)==ESP_OK&&loaded.session.remote.session_id==f.a.session.remote.session_id&&loaded.session.remote.items.size()==500,"explicit full-SID load keeps legitimate absence/CRC/framing recovery");
  FamilyCheck(SnapshotStorage()==before,"legitimate backup load never promotes or rewrites sources");
 }
 {auto f=FamilySetup(true);auto raw=f.raw;raw[57]^=1;WriteFile(f.stem+".v1",raw);const auto before=SnapshotStorage();
  (void)wqn::PruneLocalWordSessionDescriptors("");FamilyCheck(SnapshotStorage()==before,"unbound GC cannot infer full SID from corrupt primary header and colliding backup");
  wqn::LocalDescriptorRetention pins;FamilyCheck(wqn::CollectRetainedLocalSnapshots(&pins)!=ESP_OK,"unbound corrupt-header family blocks pin proof");}
 {auto f=FamilySetup(true);std::swap(f.a,f.b);WriteFile(f.stem+".v1",ReadFile(f.stem+".bak"));WriteFile(f.stem+".bak",f.raw);std::swap(f.a,f.b);FamilyHolds(f);}
 for(unsigned reference:{0U,1U,2U,3U,4U}){
  std::printf("CASE family token reference %u\n",reference);
  auto f=FamilySetup(true);std::remove((g_storage_root+f.stem+".v1").c_str());
  if(reference==1||reference==3||reference==4)WriteOutboxRecord(f.a.session.remote.session_id,reference==3);
  if(reference==4){const wqn::WordOutboxMaintenanceGate gate{[](void*){return true;},nullptr};FamilyCheck(wqn::AcknowledgeWordObservations({"observe-"+f.a.session.remote.session_id},gate)==ESP_OK,"produce actual durable ACK while deferring checkpoint reclamation");}
  if(reference==2){wqn::PersistedWordSession slot;FamilyCheck(wqn::BuildLocalWordInitialSession(f.a,96,&slot)==ESP_OK,"build actual initial retained slot");FamilyCheck(wqn::SavePersistedWordSession(slot)==ESP_OK,"persist actual original-SID slot");}
  const auto before=SnapshotStorage();const auto error=wqn::PruneLocalWordSessionDescriptors(reference==0?f.a.session.remote.session_id:"");
  FamilyCheck(error==ESP_OK&&SnapshotStorage()==before,"full-SID alias with same physical token protects active/outbox/slot family");
 }
 {auto f=FamilySetup();std::remove((g_storage_root+f.stem+".v1").c_str());FamilyCheck(wqn::PruneLocalWordSessionDescriptors("")==ESP_OK&&!PathExists(f.stem+".bak"),"known-absent unused backup family can still be reclaimed");}
 FamilyCheck(g_family_streams.empty(),"all actual FILE handles closed after every failure");
 std::printf("Descriptor family assertions: %u complete; real POSIX + production store + SDK CRC; NOT HIL\n",family_cases);
}
