#!/usr/bin/env python3
"""Installed HTTP parser/fetch/read/completion plus maintenance helpers; NOT HIL."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile
from test_outbox_forensics import function

PORT=r'''
#pragma once
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_INVALID_SIZE 0x104
#define ESP_ERR_INVALID_RESPONSE 0x108
#define ESP_ERR_TIMEOUT 0x107
#define ESP_ERR_HTTP_EAGAIN 0x7007
typedef struct {int len,raw_len;char *raw_data,*data,*output_ptr;} Buffer;
typedef Buffer esp_http_buffer_t;
typedef struct {Buffer* buffer;bool is_chunked;int status_code;uint32_t data_offset;int64_t data_process,content_length;} Response;
typedef struct Client {Response* response;bool is_chunk_complete;int state,buffer_size_rx,timeout_ms;void *transport,*parser,*parser_settings;struct{int method;} connection_info;} Client;
typedef Client* esp_http_client_handle_t;
typedef enum {HTTP_EVENT_ON_HEADER,HTTP_EVENT_ON_DATA,HTTP_EVENT_REDIRECT} esp_http_client_event_id_t;
typedef struct {esp_http_client_event_id_t event_id;Client* client;void* user_data;char *header_key,*header_value;} esp_http_client_event_t;
extern int64_t clock_us;
extern int socket_calls;
extern int response_mode;
int OnHeaderPort(Client*);
int64_t esp_http_client_fetch_headers(Client*);
int esp_http_client_read(Client*,char*,int);
int esp_http_client_get_status_code(Client*);
bool esp_http_client_is_complete_data_received(Client*);
int esp_http_client_set_timeout_ms(Client*,int);
int SetupAndFetch(Client*,Response*,Buffer*);
#ifdef __cplusplus
}
#endif
'''
C_PORTS=r'''
#include "port.h"
#include <errno.h>
#include <inttypes.h>
#include <string.h>
#include "http_parser.h"
enum {HTTP_STATE_REQ_COMPLETE_HEADER=1,HTTP_STATE_REQ_COMPLETE_DATA,HTTP_STATE_RES_COMPLETE_HEADER,HTTP_STATE_RES_ON_DATA_START};
#define HTTP_METHOD_HEAD HTTP_HEAD
#define ERR_TCP_TRANSPORT_CONNECTION_CLOSED_BY_FIN -1
#define ERR_TCP_TRANSPORT_CONNECTION_TIMEOUT 0
typedef int esp_log_level_t;
#define ESP_LOG_WARN 2
#define ESP_LOG_DEBUG 1
#define HTTP_EVENT_ERROR 3
static const char* TAG="sdk-receipt-port";
static void Log(const char* tag,const char* fmt,...){(void)tag;(void)fmt;}
static void Level(int level,const char* tag,const char* fmt,...){(void)level;(void)tag;(void)fmt;}
#define ESP_LOGD(...) Log(__VA_ARGS__)
#define ESP_LOGW(...) Log(__VA_ARGS__)
#define ESP_LOGE(...) Log(__VA_ARGS__)
#define ESP_LOG_LEVEL(...) Level(__VA_ARGS__)
int64_t clock_us=1000000;
int socket_calls=0;
int response_mode=0;
static void http_on_header_event(Client* c){(void)OnHeaderPort(c);}
void esp_http_client_cached_buf_cleanup(Buffer* b){b->raw_len=0;b->raw_data=NULL;}
const char* esp_err_to_name(int error){(void)error;return "port";}
int esp_transport_translate_error(int error){return error;}
void* esp_transport_get_error_handle(void* transport){return transport;}
void http_dispatch_event(Client* c,int e,void* p,int n){(void)c;(void)e;(void)p;(void)n;}
void http_dispatch_event_to_event_loop(int e,void* p,int n){(void)e;(void)p;(void)n;}
int esp_http_client_set_timeout_ms(Client* c,int ms){c->timeout_ms=ms;return ESP_OK;}
static const char packet[]="HTTP/1.1 200 OK\r\nContent-Length: 5\r\nX-WQN-Receipt-Source-Mac: b80600000001\r\n\r\nhello";
int esp_transport_read(void* transport,char* out,int size,int timeout){
 (void)transport;
 int call=socket_calls++;
 if(call==0){
  int bytes=(int)sizeof(packet)-1-(response_mode?5:0);
  if(size<bytes)return -1;
  memcpy(out,packet,bytes);
  return bytes;
 }
 if(response_mode==1&&call==2){
  if(size<5)return -1;
  memcpy(out,"hello",5);
  return 5;
 }
 clock_us+=(int64_t)timeout*1000;return 0;
}
static char cached[512];
static int Body(http_parser* parser,const char* data,size_t size){
 Client* c=parser->data;
 if(size>sizeof(cached))return -1;
 Buffer* buffer=c->response->buffer;
 if(buffer->output_ptr){
  memcpy(buffer->output_ptr,data,size);
  buffer->output_ptr+=size;
 }else{
  memcpy(cached,data,size);
  buffer->raw_data=cached;
 }
 buffer->raw_len+=size;
 c->response->data_process+=size;return 0;
}
@@SDK@@
int SetupAndFetch(Client* client,Response* response,Buffer* buffer){
 static http_parser parser;static http_parser_settings settings;
 memset(client,0,sizeof(*client));memset(response,0,sizeof(*response));memset(buffer,0,sizeof(*buffer));
 static char raw[512];buffer->data=raw;response->buffer=buffer;client->response=response;
 client->state=HTTP_STATE_REQ_COMPLETE_HEADER;client->buffer_size_rx=sizeof(raw);client->timeout_ms=250;
 client->parser=&parser;client->parser_settings=&settings;client->connection_info.method=HTTP_POST;
 http_parser_init(&parser,HTTP_RESPONSE);parser.data=client;
 settings.on_headers_complete=http_on_headers_complete;settings.on_body=Body;
 return esp_http_client_fetch_headers(client);
}
'''
CPP=r'''
#include "port.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string_view>
#include "services/storage_recovery_receipts.h"
using namespace wqn::services;
using namespace wqn::protocol::outbox;
int64_t esp_timer_get_time(){return clock_us;}
void vTaskDelay(unsigned ticks){clock_us+=ticks*1000;}
@@HELPERS@@
HttpContext header_context;
int observed_status=0,checks=0,failures=0;
void Check(bool ok,const char* text){++checks;if(!ok){++failures;std::printf("FAIL receipt-SDK: %s\n",text);}}
extern "C" int OnHeaderPort(Client* client){
 observed_status=esp_http_client_get_status_code(client);
 char key[]="X-WQN-Receipt-Source-Mac",value[]="b80600000001";
 esp_http_client_event_t event{HTTP_EVENT_ON_HEADER,client,&header_context,key,value};
 return HttpEvent(&event);
}
esp_err_t Drain(Client* raw){
 struct{Client* value;}client{raw};
 HttpContext context;context.budget.deadline_us=clock_us+1000000;
 esp_err_t error=ESP_OK;
 auto fail=[](esp_err_t error){return error;};
 std::unique_ptr<char[]> body(new char[kMaxReceiptResponseBytes+1]);
 @@DRAIN@@
 Check(received==5&&std::string_view(body.get(),received)=="hello","production drain retains complete SDK-prefetched bytes");
 return ESP_OK;
}
int main(){
 Client client;Response response;Buffer buffer;
 header_context.budget.deadline_us=clock_us+1000000;std::strcpy(header_context.mac,"b80600000001");
 Check(SetupAndFetch(&client,&response,&buffer)==5,"installed SDK fetch/parser accepts complete header/body packet");
 Check(observed_status==-1&&response.status_code==200,"last header event precedes publication of final status");
 Check(header_context.error==ESP_OK&&header_context.source_ok,"production header verifier accepts only the SDK pending sentinel");
 Check(esp_http_client_is_complete_data_received(&client)&&buffer.raw_len==5,"SDK parser complete is not SDK body buffer drained");
 Check(Drain(&client)==ESP_OK,"production response drain accepts complete bytes");
 Check(socket_calls==1&&buffer.raw_len==0,"prefetch drain performs no extra socket wait");
 for(response_mode=1;response_mode<=2;++response_mode){
  socket_calls=0;
  header_context=HttpContext{};
  header_context.budget.deadline_us=clock_us+1000000;
  std::strcpy(header_context.mac,"b80600000001");
  Check(SetupAndFetch(&client,&response,&buffer)==5&&buffer.raw_len==0,"headers arrive before body");
  const auto start=clock_us;
  const auto drained=Drain(&client);
  if(response_mode==1){
   Check(drained==ESP_OK&&socket_calls==3,"one EAGAIN resumes same SDK response");
   Check(clock_us-start<1000000,"recoverable idle gap stays within the original deadline");
  }else{
   Check(drained==ESP_ERR_TIMEOUT&&socket_calls>2,"permanent EAGAIN stops at the original deadline");
   Check(clock_us-start==1000000,"idle reads cannot extend the absolute deadline");
  }
 }
 std::printf("Recovery receipt SDK boundary: %d checks, %d failures (installed SDK/parser plus production helpers; transport/layout/header-notification ports; NOT HIL)\n",checks,failures);
 return failures?1:0;
}
'''


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation',choices=['skip-drain','reject-pending-status'])
    args=parser.parse_args();root=Path(__file__).resolve().parents[1]
    sdk=Path(os.environ.get('IDF_PATH','/home/unknow/esp/esp-idf-v5.5'))
    sdk_source=(sdk/'components/esp_http_client/esp_http_client.c').read_text()
    sdk_bodies='\n'.join(function(sdk_source,s) for s in ['static int http_on_headers_complete(',
        'bool esp_http_client_is_complete_data_received(','int esp_http_client_read(','int64_t esp_http_client_fetch_headers(',
        'int esp_http_client_get_status_code('])
    source=(root/'main/services/storage_recovery_receipts.cpp').read_text()
    helpers='\n'.join(function(source,s)+(';' if s.startswith('struct ') else '') for s in [
        'esp_err_t BudgetError(','struct HttpContext {','bool SameAscii(','esp_err_t ApplyTimeout(','bool NoStore(','esp_err_t HttpEvent('])
    start=source.index('    size_t received=0;')
    end=source.index("    body.get()[received]='\\0';",start)
    drain=source[start:end]
    if args.mutation=='skip-drain':
        assert drain.count('while (true)')==1;drain=drain.replace('while (true)','while (!esp_http_client_is_complete_data_received(client.value))')
    if args.mutation=='reject-pending-status':
        old='previous > 0 && previous != 200';assert helpers.count(old)==1;helpers=helpers.replace(old,'previous != 0 && previous != 200')
    with tempfile.TemporaryDirectory(prefix='wqn-receipt-sdk-') as temp:
        p=Path(temp);(p/'port.h').write_text(PORT);(p/'esp_err.h').write_text('#pragma once\n#include "port.h"\n')
        (p/'sdk.c').write_text(C_PORTS.replace('@@SDK@@',sdk_bodies))
        (p/'main.cpp').write_text(CPP.replace('@@HELPERS@@',helpers).replace('@@DRAIN@@',drain))
        flags=['-Wall','-Wextra','-Werror','-I'+str(p),'-I'+str(sdk/'components/http_parser'),
            '-fsanitize=address,undefined','-fno-sanitize-recover=all','-fno-pie']
        subprocess.run(['gcc','-std=gnu11',*flags,'-c',str(p/'sdk.c'),'-o',str(p/'sdk.o')],check=True,timeout=30)
        subprocess.run(['gcc','-std=gnu11',*flags,'-c',str(sdk/'components/http_parser/http_parser.c'),'-o',str(p/'parser.o')],check=True,timeout=30)
        subprocess.run(['g++','-std=c++17',*flags,'-I'+str(root/'main'),'-I'+str(root/'components/device_protocol/include'),
            '-DWQN_OUTBOX_RECEIPTS_SCHEMA_SHA256="fixture"',str(p/'main.cpp'),str(p/'sdk.o'),str(p/'parser.o'),
            '-no-pie','-o',str(p/'test')],check=True,timeout=30)
        return subprocess.run([str(p/'test')],timeout=15).returncode


if __name__=='__main__':raise SystemExit(main())
