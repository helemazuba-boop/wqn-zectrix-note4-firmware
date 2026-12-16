#!/usr/bin/env python3
"""Real SDK PHY fallback/store across actual linker wrappers and boot latch; NOT HIL."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile
from test_outbox_forensics import function

PHY_PORTS=r'''
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "nvs.h"
typedef struct {uint8_t value[8];} esp_phy_init_data_t;
typedef struct {uint8_t mac[6],value[32];} esp_phy_calibration_data_t;
typedef int esp_phy_calibration_mode_t;
#define CONFIG_ESP_PHY_CALIBRATION_AND_DATA_STORAGE 1
#define CONFIG_ESP_PHY_CALIBRATION_MODE 0
#define PHY_RF_CAL_NONE 1
#define PHY_RF_CAL_FULL 2
#define ESP_CAL_DATA_CHECK_FAIL 1
#define RESET_REASON_CORE_DEEP_SLEEP 7
#define PHY_NAMESPACE "phy"
#undef ESP_ERROR_CHECK
#define ESP_ERROR_CHECK(x) do {if((x)!=ESP_OK)abort();}while(0)
static const char* TAG="SDK-phy-port";
static void Log(const char* tag,const char* fmt,...){(void)tag;(void)fmt;}
#define ESP_LOGI(...) Log(__VA_ARGS__)
#define ESP_LOGE(...) Log(__VA_ARGS__)
#define ESP_LOGW(...) Log(__VA_ARGS__)
#define ESP_LOGD(...) Log(__VA_ARGS__)
static char version[]="synthetic-sdk-PHY";
static char* get_phy_version_str(void){return version;}
static const esp_phy_init_data_t init_data={{0}};
static const esp_phy_init_data_t* esp_phy_get_init_data(void){return &init_data;}
static void esp_phy_release_init_data(const esp_phy_init_data_t* p){(void)p;}
static int esp_rom_get_reset_reason(int cpu){(void)cpu;return 0;}
static esp_err_t esp_efuse_mac_get_default(uint8_t* mac){memset(mac,1,6);return ESP_OK;}
static int register_chipv7_phy(const esp_phy_init_data_t* data,esp_phy_calibration_data_t* cal,int mode){(void)data;(void)cal;(void)mode;return ESP_CAL_DATA_CHECK_FAIL;}
static esp_err_t load_cal_data_from_nvs_handle(nvs_handle_t handle,esp_phy_calibration_data_t* data){(void)handle;(void)data;return ESP_ERR_NVS_NOT_FOUND;}
extern unsigned sdk_stores;
static esp_err_t store_cal_data_to_nvs_handle(nvs_handle_t handle,const esp_phy_calibration_data_t* data){++sdk_stores;return nvs_set_blob(handle,"cal_data",data,sizeof(*data));}
@@SDK@@
'''
NVS_PORTS=r'''
#include <string.h>
#include "nvs.h"
unsigned opens=0,readwrite_opens=0,writes=0,sdk_stores=0;
unsigned char media[64];
esp_err_t nvs_open_from_partition(const char* partition,const char* name,nvs_open_mode_t mode,nvs_handle_t* out){
 (void)partition;(void)name;++opens;if(mode!=NVS_READONLY)++readwrite_opens;*out=77;return ESP_OK;
}
esp_err_t nvs_open(const char* name,nvs_open_mode_t mode,nvs_handle_t* out){return nvs_open_from_partition("nvs",name,mode,out);}
void nvs_close(nvs_handle_t handle){(void)handle;}
esp_err_t nvs_set_blob(nvs_handle_t handle,const char* key,const void* data,size_t size){
 (void)handle;(void)key;(void)data;(void)size;++writes;media[0]++;return ESP_OK;
}
'''
MAIN=r'''
#include <cstdio>
#include <cstring>
#include <string>
#include "nvs.h"
#include "runtime/storage_evidence.h"
extern "C" {void esp_phy_load_cal_and_init();extern unsigned opens,readwrite_opens,writes,sdk_stores;extern unsigned char media[64];}
bool owner=false;
namespace wqn::services {bool IsStorageServiceTask(){return owner;}}
int main(int argc,char** argv){
 if(argc!=2)return 2;
 const std::string scenario=argv[1];
 bool recovery=scenario!="normal-PHY"&&scenario!="normal-partition";
 if(recovery){
  auto error=scenario=="preservation-PHY"?wqn::runtime::EnterStorageEvidenceBootPreservation():
   wqn::runtime::EnterStorageEvidenceBootRecovery(ESP_FAIL,3);
  if(error!=ESP_OK)return 2;
 }
 owner=scenario=="owner-write";
 unsigned checks=0,failures=0;
 auto check=[&](bool good,const char* label){++checks;if(!good){++failures;std::printf("FAIL recovery-NVS: %s\n",label);}};
 if(scenario.find("PHY")!=std::string::npos){
  esp_phy_load_cal_and_init();
  check(opens>=1,"actual SDK PHY loads calibration through a read-only handle");
  if(recovery){
   check(readwrite_opens==0&&sdk_stores==0&&writes==0,"SDK full-calibration fallback cannot write recovery NVS");
   unsigned char empty[64]={};check(std::memcmp(media,empty,sizeof(media))==0,"original source media unchanged");
  }else check(readwrite_opens==1&&sdk_stores==1&&writes==1,"normal boot retains SDK calibration persistence");
 }else{
  nvs_handle_t handle=99;
  nvs_open_mode_t mode=scenario=="read-only"?NVS_READONLY:NVS_READWRITE;
  esp_err_t error=scenario=="regular-write"?nvs_open("test",mode,&handle):
   nvs_open_from_partition("nvs","test",mode,&handle);
  bool refused=recovery&&!owner&&mode!=NVS_READONLY;
  check(error==(refused?ESP_ERR_NVS_READ_ONLY:ESP_OK),"both NVS entry points retain owner/read-only admission");
  check(refused?(handle==0&&opens==0):(handle==77&&opens==1),"denied open exposes no handle and never reaches underlying SDK");
  check(writes==0,"opening a handle alone never writes fixture media");
 }
 std::printf("Recovery NVS guard: %u checks, %u failures (production guard/boot mode; installed SDK PHY load/store; linker and NVS ports; NOT HIL)\n",checks,failures);
 return failures?1:0;
}
'''


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation',choices=['no-open-wrap','no-partition-wrap','allow-recovery-writes'])
    args=parser.parse_args();root=Path(__file__).resolve().parents[1]
    sdk=Path(os.environ.get('IDF_PATH','/home/unknow/esp/esp-idf-v5.5'))
    phy=(sdk/'components/esp_phy/src/phy_init.c').read_text()
    bodies='\n'.join(function(phy,s) for s in ['esp_err_t esp_phy_load_cal_data_from_nvs(',
        'esp_err_t esp_phy_store_cal_data_to_nvs(','void esp_phy_load_cal_and_init('])
    guard=(root/'main/runtime/recovery_nvs_guard.cpp').read_text()
    if args.mutation=='allow-recovery-writes':
        old='return mode != NVS_READONLY';assert guard.count(old)==1;guard=guard.replace(old,'return false && mode != NVS_READONLY')
    with tempfile.TemporaryDirectory(prefix='wqn-recovery-nvs-guard-') as temp:
        p=Path(temp);(p/'sdkconfig.h').write_text('#pragma once\n');(p/'phy.c').write_text(PHY_PORTS.replace('@@SDK@@',bodies))
        (p/'nvs.c').write_text(NVS_PORTS);(p/'main.cpp').write_text(MAIN);(p/'guard.cpp').write_text(guard)
        (p/'services').mkdir();(p/'services/storage_service.h').write_text('#pragma once\nnamespace wqn::services{bool IsStorageServiceTask();}\n')
        flags=['-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-fno-sanitize-recover=all','-fno-pie',
            '-I'+str(p),'-I'+str(root/'main'),'-I'+str(sdk/'components/nvs_flash/include'),'-I'+str(sdk/'components/esp_common/include')]
        for name in ['phy','nvs']:
            subprocess.run(['gcc','-std=c11',*flags,'-c',str(p/(name+'.c')),'-o',str(p/(name+'.o'))],check=True,timeout=30)
        # Supply __real aliases when intentionally removing one wrapper; this
        # keeps the control linkable and exercises the wrong runtime path.
        aliases=[]
        for name,mutation in [('nvs_open','no-open-wrap'),('nvs_open_from_partition','no-partition-wrap')]:
            aliases.append('-Wl,--defsym=__real_'+name+'='+name if args.mutation==mutation else '-Wl,--wrap='+name)
        subprocess.run(['g++','-std=c++17',*flags,str(p/'guard.cpp'),str(root/'main/runtime/storage_evidence_mode.cpp'),
            str(p/'main.cpp'),str(p/'phy.o'),str(p/'nvs.o'),*aliases,'-no-pie','-o',str(p/'test')],check=True,timeout=30)
        scenarios=['normal-PHY','recovery-PHY','preservation-PHY','regular-write','partition-write','read-only','owner-write','normal-partition']
        failed=checks=0
        for case in scenarios:
            done=subprocess.run([str(p/'test'),case],text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=10)
            print('case='+case+'\n'+done.stdout,end='',flush=True)
            import re
            match=re.search(r'Recovery NVS guard: (\d+) checks, (\d+) failures',done.stdout)
            if done.returncode not in (0,1) or match is None:raise RuntimeError('NVS guard fixture infrastructure failed')
            checks+=int(match[1]);failed+=int(match[2])
        print(f'Recovery NVS guard total: {len(scenarios)} cases, {checks} checks, {failed} failures; NOT HIL')
        return bool(failed)


if __name__=='__main__':raise SystemExit(main())
