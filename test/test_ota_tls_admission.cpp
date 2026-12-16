// Complete shipped OTA status/start/check/install family plus real parser/coordinator/worker/raw
// adapter. Only SDK/RTOS/clock/TLS/flash effects are passive doubles. No target ABI/TLS/crypto proof.
#include "ota_update.hpp"
#include "mqtt_ha.hpp"
#include "ota_recovery_memory.hpp"
#include "ota_writer.hpp"
#include "ota_bootloader_references.hpp"
#include "ota_manifest.hpp"
#include "ota_hash.hpp"
#include <esp_random.h>
#include "logic/json_syntax.hpp"
#include "logic/ota_changelog_range.hpp"
#include "logic/tls_memory.hpp"
#include "rtos_guard.hpp"
#include "task_config.hpp"
#include "stack_watch.hpp"
#include "freertos/task.h"
#include <esp_tls.h>
#include <esp_crt_bundle.h>
#include <esp_timer.h>
#include <esp_http_server.h>
#include <sys/socket.h>
#include <esp_heap_caps.h>
#include <cJSON.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <memory>
#include <string_view>
#include <new>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <vector>

uint32_t esp_random(){ return 0x12345678; } // Passive deterministic boot nonce, no entropy claim.
namespace fixture {
extern thread_local bool network_thread;
void observe_body_allocation(std::size_t);
}
#if defined(__GNUC__) && !defined(__clang__)
#define TEST_NOIPA __attribute__((noipa))
#elif defined(__clang__)
#define TEST_NOIPA __attribute__((noinline))
#else
#define TEST_NOIPA
#endif
static std::atomic<bool> fail_body_reserve{false};
static std::atomic<bool> fail_nothrow_alloc{false};
static std::atomic<int> fail_body_alloc_countdown{0};
TEST_NOIPA void* operator new(std::size_t n) {
    fixture::observe_body_allocation(n);
    if (!fixture::network_thread && n>=1536 && n<16384) {
        if (fail_body_reserve.exchange(false)) throw std::bad_alloc();
        int rem = fail_body_alloc_countdown.load(std::memory_order_relaxed);
        while (rem > 0 && !fail_body_alloc_countdown.compare_exchange_weak(rem, rem - 1, std::memory_order_acq_rel)) {}
        if (rem == 1) throw std::bad_alloc();
    }
    if (void* p=std::malloc(n?n:1)) return p;
    throw std::bad_alloc();
}
TEST_NOIPA void operator delete(void* p) noexcept {std::free(p);}
TEST_NOIPA void operator delete(void* p,std::size_t) noexcept {std::free(p);}
// Pair scalar nothrow allocation (e.g. OtaOperation) with malloc/free without tripping body tracking.
TEST_NOIPA void* operator new(std::size_t n,const std::nothrow_t&) noexcept {
    if (fail_nothrow_alloc.exchange(false)) return nullptr;
    return std::malloc(n?n:1);
}
TEST_NOIPA void operator delete(void* p,const std::nothrow_t&) noexcept {::operator delete(p);}
namespace fixture {
std::atomic<int> checks{0};
[[noreturn]] void failed(int line,const char* expression){
 // Deliberate negative fixtures terminate their owned process without a joinable-thread
 // global destructor replacing the first CHECK exit. Positive normal execution joins/reclaims.
 std::cerr<<"OTA application "<<line<<": "<<expression<<'\n'<<std::flush;std::_Exit(1);
}
#define CHECK(x) do { ++fixture::checks; if(!(x))fixture::failed(__LINE__,#x); } while(false)
std::atomic<bool> track_manifest_lifetime{false};
struct BodyAllocationEvent { std::size_t size; int init_calls; int destroys; };
std::array<BodyAllocationEvent, 16> body_allocation_events{};
std::atomic<size_t> live_manifest_allocations{0},manifest_allocations{0},body_allocations{0};
extern std::atomic<int> init_calls,destroys;
void observe_body_allocation(std::size_t n){
 if(!network_thread && track_manifest_lifetime && n>=1536 && n<16384){
  const size_t index=body_allocations.fetch_add(1);
  if(index>0)CHECK(live_manifest_allocations==0);
  if(index<body_allocation_events.size())
   body_allocation_events[index]={n,init_calls.load(),destroys.load()};
 }
}
void* tracked_json_allocate(size_t n){
 void* p=std::malloc(n);
 if(p){++live_manifest_allocations;++manifest_allocations;}
 return p;
}
void tracked_json_release(void* p){
 if(p){CHECK(live_manifest_allocations.fetch_sub(1)>0);std::free(p);}
}
std::atomic<uint64_t> now{0};
thread_local bool network_thread=false;
std::thread worker;
std::mutex connection_mutex;
std::condition_variable connection_ready;
bool hold_connect=false,release_connect=false,connect_entered=false;
bool hold_image_read=false,image_read_entered=false;
std::atomic<int> init_calls{0},connects{0},destroys{0},reads{0},deletes{0};
std::atomic<int> begins{0},writes{0},ends{0},selectors{0},aborts{0},restart_calls{0};
int http_server_marker;
void (*queued_http_work)(void*)=nullptr;
void* queued_http_argument=nullptr;
unsigned queue_calls=0;
bool queue_ok=true,queue_throw_before=false,queue_throw_after=false,queue_inline=false;
bool http_request_live=false;
bool async_copy_ok=true;
unsigned async_copies=0,async_completions=0,upload_reads=0;
size_t upload_cursor=0;
int upload_fail_at=-1;
int upload_throw_at=-1;
bool upload_throw_bad_alloc=false;
int upload_flip_channel_at=-1;
int upload_expire_at=-1;
bool upload_expire_on_end=false;
std::string upload_body,upload_reply,upload_status;
std::string written_image;
bool throw_entry_sample=false;
bool require_error_owner=false;
void check_status_owner();
std::vector<size_t> largest_samples;
size_t largest_cursor=0;
size_t recovery_required=tk::kOtaTlsRecordCapacityB;
size_t entry_required=tk::kOtaRecoveryEntryRequiredB,entry_largest=65536;
unsigned entry_heap_reads=0;
size_t entry_sample();
std::mutex heap_mutex;
// Independent diagnostic samples must not consume or replace the policy sample sequence.
constexpr size_t diagnostic_free=1000000,diagnostic_largest=22222;
std::atomic<unsigned> info_calls{0};
std::atomic<unsigned> warn_calls{0};
std::atomic<bool> throw_memory_log{false},throw_memory_sample{false};
tk::MqttOtaPauseResult mqtt_ota_pause_mode=tk::MqttOtaPauseResult::NotNeeded;
size_t mqtt_ota_pause_frees_to=0;
std::atomic<unsigned> mqtt_ota_pause_calls{0},mqtt_ota_resume_calls{0};
std::atomic<bool> mqtt_ota_paused{false};
std::atomic<size_t> delivered_bytes{0},header_end_bytes{0};
size_t read_limit=71;
struct MemoryRecord {
 unsigned generation;unsigned long long origin;const char* phase;size_t free,largest,delivered,header_end;
};
std::mutex memory_records_mutex;
std::vector<MemoryRecord> memory_records;
std::vector<MemoryRecord> records(){
 std::lock_guard<std::mutex> lock(memory_records_mutex);return memory_records;
}
size_t phase_count(const std::vector<MemoryRecord>& rows,const char* phase){
 return static_cast<size_t>(std::count_if(rows.begin(),rows.end(),[&](const auto& row){
  return std::strcmp(row.phase,phase)==0;
 }));
}
std::atomic<bool> init_null{false};
std::atomic<bool> cleanup_hook_armed{false},cleanup_hook_entered{false},cleanup_hook_released{false};
std::atomic<bool> worker_returned{false},worker_paused_after_cleanup{false};
bool changelog_destroy_fails=false,jump_image_clock=false,image_clock_jumped=false;
bool reject_late_effect=false,raw_handle_live=false;
int raw_write_error_at=0,raw_write_error=ESP_OK;
bool connect_ok=true,create_ok=true,lock_ok=true,throw_create=false;
esp_ota_img_states_t sdk_state=ESP_OTA_IMG_VALID;
int queries=0;
TaskFunction_t selected_task=nullptr;
void* selected_argument=nullptr;
unsigned selected_stack=0,selected_priority=0;
std::string manifest;
std::string changelog="{\"version\":\"1.6.3\",\"changelog\":\"A change\"}";
unsigned changelog_status=200;
int raw_end_error=ESP_OK,raw_select_error=ESP_OK,raw_abort_error=ESP_OK;
std::string terminal_case;
std::string image_version="1.6.3",extra_header;
std::vector<std::string> redirect_locations,requested_requests;
int image_mutation=0;
struct TlsConnection {std::string request,response;size_t offset=0;};
TlsConnection connection;
esp_tls_t tls{};
esp_partition_t running{ESP_PARTITION_TYPE_APP,0,0x210000,0x1f0000};
esp_partition_t inactive{ESP_PARTITION_TYPE_APP,0,0x20000,0x1f0000};
esp_app_desc_t running_description{};
std::string retained_idf = "v6.1", candidate_idf = "v6.1.1";
std::array<uint8_t, 0x7000> boot_region{};
esp_err_t boot_desc_result = ESP_OK;
bool boot_mapped = false;
std::string image_elf_hex(){
 constexpr char hex[]="0123456789abcdef";std::string out;
 for(size_t i=0;i<32;++i){uint8_t b=static_cast<uint8_t>(0xa0+i);out+=hex[b>>4];out+=hex[b&15];}
 return out;
}
std::string image_body(){
 std::string result(1024,'x');esp_image_header_t image{};image.magic=ESP_IMAGE_HEADER_MAGIC;
 esp_app_desc_t desc{};desc.magic_word=ESP_APP_DESC_MAGIC_WORD;
 std::snprintf(desc.version,sizeof(desc.version),"%s",image_version.c_str());
 std::snprintf(desc.idf_ver,sizeof(desc.idf_ver),"%s",candidate_idf.c_str());
 std::snprintf(desc.project_name,sizeof(desc.project_name),"tesla-key-esp32");
 for(size_t i=0;i<32;++i)desc.app_elf_sha256[i]=static_cast<uint8_t>(0xa0+i);
 if(image_mutation==4)desc.app_elf_sha256[0]^=1;
 if(image_mutation==5)std::memset(desc.app_elf_sha256,0,sizeof(desc.app_elf_sha256));
 std::memcpy(result.data(),&image,sizeof(image));
 std::memcpy(result.data()+sizeof(image)+sizeof(esp_image_segment_header_t),&desc,sizeof(desc));
 if(image_mutation==1)result[900]^=1;
 if(image_mutation==2)result.pop_back();
 if(image_mutation==3)result+='x';
 return result;
}
std::string selected_manifest(std::string_view version="1.6.3",bool include_elf=true){
 const auto image=image_body();tk::ota::Digest digest{};
 CHECK(tk::ota::sha256(image.data(),image.size(),digest)==PSA_SUCCESS);
 constexpr char hex[]="0123456789abcdef";std::string hash;
 for(auto b:digest){hash+=hex[b>>4];hash+=hex[b&15];}
 return "{\"version\":\""+std::string(version)+"\",\"builds\":[{\"parts\":[{\"path\":\"tesla-key-esp32.bin\",\"offset\":131072,\"size\":"+
  std::to_string(image.size())+",\"sha256\":\""+hash+"\""+(include_elf?",\"elf_sha256\":\""+image_elf_hex()+"\"":"")+"}]}]}";
}
void join_worker(){if(worker.joinable())worker.join();}
[[noreturn]] void check_uncertain_terminal();
void check_writer_owner();
void check_effect_admission();
}
struct HostSemaphore {std::mutex mutex;};
extern "C" SemaphoreHandle_t xSemaphoreCreateMutex(){return fixture::lock_ok?new HostSemaphore:nullptr;}
extern "C" BaseType_t xSemaphoreTake(SemaphoreHandle_t p,TickType_t){
 fixture::check_status_owner();p->mutex.lock();return pdTRUE;
}
extern "C" BaseType_t xSemaphoreGive(SemaphoreHandle_t p){p->mutex.unlock();return pdTRUE;}
extern "C" void vSemaphoreDelete(SemaphoreHandle_t p){delete p;}
extern "C" BaseType_t xTaskCreate(TaskFunction_t task,const char* name,uint32_t stack,void* arg,
                                  UBaseType_t priority,TaskHandle_t*){
 CHECK(stack==8192);
 if(fixture::throw_create)throw std::bad_alloc();
 if(!fixture::create_ok)return pdFAIL;
 if(std::strcmp(name,"ota_net")==0){
  CHECK(task==tk::ota::ota_network_task&&!fixture::worker.joinable());
  fixture::worker=std::thread([task,arg]{fixture::network_thread=true;task(arg);});
 }else{
  CHECK(std::strcmp(name,"ota")==0||std::strcmp(name,"ota_chk")==0);
  fixture::selected_task=task;fixture::selected_argument=arg;
  fixture::selected_stack=stack;fixture::selected_priority=priority;
 }
 return pdPASS;
}
extern "C" void vTaskDelete(TaskHandle_t p){
 CHECK(p==nullptr);++fixture::deletes;
 if(fixture::network_thread){fixture::worker_returned=true;fixture::connection_ready.notify_all();}
}
extern "C" void vTaskDelay(TickType_t ticks){
 CHECK(ticks>=1);
 if(fixture::network_thread){
  if(fixture::cleanup_hook_released){fixture::worker_paused_after_cleanup=true;fixture::connection_ready.notify_all();}
  std::this_thread::yield();return;
 }
 // Hold the fixture clock until the actual cleanup CAS has captured its old word.
 // The separate hook advances it only after that read; no production clock is replaced.
 if(fixture::cleanup_hook_armed&&!fixture::cleanup_hook_entered){
  std::this_thread::sleep_for(std::chrono::microseconds(50));return;
 }
 if(ticks==pdMS_TO_TICKS(10000)&&(fixture::terminal_case=="uncertain"||fixture::terminal_case=="upload-uncertain"||fixture::terminal_case=="upload-abort-uncertain"))fixture::check_uncertain_terminal();
 fixture::now.fetch_add(pdTICKS_TO_MS(ticks));
 if(ticks==pdMS_TO_TICKS(10)&&!fixture::hold_connect&&!fixture::hold_image_read&&fixture::worker.joinable()&&!fixture::worker_returned.load())
  std::this_thread::sleep_for(std::chrono::milliseconds(1));
 else
  std::this_thread::sleep_for(std::chrono::microseconds(50));
}
extern "C" TickType_t xTaskGetTickCount(){return pdMS_TO_TICKS(fixture::now.load());}
extern "C" UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t p){CHECK(p==nullptr);return 2048;}
std::int64_t esp_timer_get_time(){return static_cast<int64_t>(fixture::now.load()*1000);}
size_t heap_caps_get_largest_free_block(unsigned caps){
 CHECK(caps==(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT));
 // Actual calls before Operation creation run on the caller; TLS calls run on the owned worker.
 // Distinct named reference inputs keep the new entry sample from shifting TLS guard oracles.
 if(!fixture::network_thread)return fixture::entry_sample();
 std::lock_guard<std::mutex> lock(fixture::heap_mutex);
 CHECK(!fixture::largest_samples.empty());
 // Repeat the last physical sample. Sample exhaustion cannot be the negative oracle.
 const size_t index=std::min(fixture::largest_cursor++,fixture::largest_samples.size()-1);
 return fixture::largest_samples[index];
}
void heap_caps_get_info(multi_heap_info_t* info,std::uint32_t caps){
 CHECK(info&&caps==(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT));++fixture::info_calls;
 if(fixture::throw_memory_sample)throw std::bad_alloc();
 info->total_free_bytes=fixture::diagnostic_free;info->largest_free_block=fixture::diagnostic_largest;
}
[[maybe_unused]] size_t esp_get_free_heap_size(){return 1000000;}
int esp_crt_bundle_attach(void*){return 0;}
esp_tls_t* esp_tls_init(){++fixture::init_calls;return fixture::init_null?nullptr:&fixture::tls;}
int esp_tls_conn_new_sync(const char* host,int count,int port,const esp_tls_cfg_t* cfg,esp_tls_t* p){
 CHECK(p==&fixture::tls&&port==443&&count>0&&count<=253);
 CHECK(std::string(host,static_cast<size_t>(count))==cfg->common_name);
 CHECK(!cfg->skip_common_name&&cfg->crt_bundle_attach==esp_crt_bundle_attach&&cfg->timeout_ms>0);
 ++fixture::connects;fixture::connection={};fixture::delivered_bytes=fixture::header_end_bytes=0;
 std::unique_lock<std::mutex> lock(fixture::connection_mutex);fixture::connect_entered=true;
 fixture::connection_ready.notify_all();
 fixture::connection_ready.wait(lock,[]{return !fixture::hold_connect||fixture::release_connect;});
 return fixture::connect_ok?1:-1;
}
ssize_t esp_tls_conn_write(esp_tls_t* p,const void* data,size_t n){
 CHECK(p==&fixture::tls);fixture::connection.request.append(static_cast<const char*>(data),n);
 return static_cast<ssize_t>(n);
}
ssize_t esp_tls_conn_read(esp_tls_t* p,void* out,size_t n){
 CHECK(p==&fixture::tls);++fixture::reads;auto& c=fixture::connection;
 if(c.response.empty()){
  CHECK(c.request.find("Accept-Encoding: identity\r\n")!=std::string::npos);
  fixture::requested_requests.push_back(c.request);
  if(!fixture::redirect_locations.empty()){
   const auto loc=fixture::redirect_locations.front();
   fixture::redirect_locations.erase(fixture::redirect_locations.begin());
   c.response="HTTP/1.1 302 Found\r\nLocation: "+loc+"\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
  }else{
   const bool change=c.request.find("changelog.json")!=std::string::npos;
   const bool image=c.request.find(".bin")!=std::string::npos;
   const std::string payload=image?fixture::image_body():change?fixture::changelog:fixture::manifest;
   const unsigned status=change?fixture::changelog_status:200;
   c.response="HTTP/1.1 "+std::to_string(status)+" Fixture\r\n"+fixture::extra_header+"Content-Length: "+
     std::to_string(payload.size())+"\r\nConnection: close\r\n\r\n"+payload;
  }
  fixture::header_end_bytes=c.response.find("\r\n\r\n")+4;
 }
 if(fixture::hold_image_read&&c.request.find(".bin")!=std::string::npos&&c.offset>=600){
  std::unique_lock<std::mutex> lock(fixture::connection_mutex);fixture::image_read_entered=true;
  fixture::connection_ready.notify_all();
  fixture::connection_ready.wait(lock,[]{return fixture::release_connect;});
 }
 if(fixture::jump_image_clock&&!fixture::image_clock_jumped&&
    c.request.find(".bin")!=std::string::npos&&c.offset>=600){
  fixture::image_clock_jumped=true;fixture::now=30000;
 }
 const size_t take=std::min({n,fixture::read_limit,c.response.size()-c.offset});
 std::memcpy(out,c.response.data()+c.offset,take);c.offset+=take;
 fixture::delivered_bytes=c.offset;return static_cast<ssize_t>(take);
}
int esp_tls_conn_destroy(esp_tls_t* p){
 CHECK(p==&fixture::tls);++fixture::destroys;
 return fixture::changelog_destroy_fails&&fixture::connection.request.find("changelog.json")!=std::string::npos?-1:0;
}
esp_err_t esp_ota_get_bootloader_description(const esp_partition_t* partition,esp_bootloader_desc_t* out){
 CHECK(partition==nullptr && out);std::snprintf(out->idf_ver,sizeof(out->idf_ver),"%s",fixture::retained_idf.c_str());
 return fixture::boot_desc_result;
}
esp_err_t esp_partition_mmap(const esp_partition_t* p,size_t offset,size_t size,unsigned space,const void** out,esp_partition_mmap_handle_t* handle){
 CHECK(p->address==0x1000 && p->size==0x7000 && offset==0 && size==0x7000 && space==ESP_PARTITION_MMAP_DATA && !fixture::boot_mapped);
 *out=fixture::boot_region.data();*handle=1;fixture::boot_mapped=true;return ESP_OK;
}
void esp_partition_munmap(esp_partition_mmap_handle_t handle){ CHECK(handle==1 && fixture::boot_mapped);fixture::boot_mapped=false; }
const esp_app_desc_t* esp_app_get_description(){return &fixture::running_description;}
const esp_partition_t* esp_ota_get_running_partition(){return &fixture::running;}
const esp_partition_t* esp_ota_get_next_update_partition(const esp_partition_t* p){CHECK(p==nullptr);return &fixture::inactive;}
esp_err_t esp_ota_get_state_partition(const esp_partition_t* p,esp_ota_img_states_t* state){
 CHECK(p==&fixture::running);++fixture::queries;*state=fixture::sdk_state;return ESP_OK;
}
esp_err_t esp_ota_check_image_validity(esp_partition_type_t t,const esp_image_header_t* h,const esp_app_desc_t*){
 CHECK(t==ESP_PARTITION_TYPE_APP);return h->magic==ESP_IMAGE_HEADER_MAGIC?ESP_OK:ESP_ERR_OTA_VALIDATE_FAILED;
}
esp_err_t esp_ota_begin(const esp_partition_t* p,size_t n,esp_ota_handle_t* h){
 CHECK(!fixture::network_thread&&p==&fixture::inactive&&n==OTA_WITH_SEQUENTIAL_WRITES);
 fixture::check_effect_admission();CHECK(!fixture::raw_handle_live);
 ++fixture::begins;fixture::raw_handle_live=true;*h=1;return ESP_OK;
}
esp_err_t esp_ota_write(esp_ota_handle_t h,const void* bytes,size_t n){
 CHECK(!fixture::network_thread&&h==1&&bytes&&n&&n<=1024&&fixture::raw_handle_live);
 fixture::check_effect_admission();const int call=++fixture::writes;
 fixture::written_image.append(static_cast<const char*>(bytes),n);
 return call==fixture::raw_write_error_at?fixture::raw_write_error:ESP_OK;
}
esp_err_t esp_ota_end(esp_ota_handle_t h){
 CHECK(!fixture::network_thread&&h==1&&fixture::raw_handle_live);fixture::check_effect_admission();
 ++fixture::ends;fixture::raw_handle_live=false;
 if(fixture::upload_expire_on_end)fixture::now=300000;
 return fixture::raw_end_error; // Consumed on every SDK return.
}
esp_err_t esp_ota_abort(esp_ota_handle_t h){
 CHECK(!fixture::network_thread&&h==1&&fixture::raw_handle_live);fixture::check_writer_owner();
 ++fixture::aborts;if(fixture::raw_abort_error==ESP_OK)fixture::raw_handle_live=false;
 return fixture::raw_abort_error; // Abort is permitted after deadline.
}
esp_err_t esp_ota_set_boot_partition(const esp_partition_t* p){
 CHECK(!fixture::network_thread&&p==&fixture::inactive&&fixture::ends==1);
 fixture::check_effect_admission();CHECK(!fixture::raw_handle_live);
 ++fixture::selectors;return fixture::raw_select_error;
}
static void fixture_log(const char* tag,const char* format,...){
 if(std::strcmp(tag,"ota_mem")!=0)return;
 CHECK(std::strcmp(format,"g=%u t0=%llu phase=%.24s internal_free=%zu internal_largest=%zu")==0);
 if(fixture::throw_memory_log)throw std::bad_alloc();
 va_list args;va_start(args,format);
 const unsigned generation=va_arg(args,unsigned);
 const auto origin=va_arg(args,unsigned long long);
 const char* phase=va_arg(args,const char*);
 const size_t free=va_arg(args,size_t),largest=va_arg(args,size_t);va_end(args);
 std::lock_guard<std::mutex> lock(fixture::memory_records_mutex);
 fixture::memory_records.push_back({generation,origin,phase,free,largest,
   fixture::delivered_bytes.load(),fixture::header_end_bytes.load()});
}
static void fixture_log_warn(const char* tag,const char* format,...){
 ++fixture::warn_calls;
 (void)tag;(void)format;
}
#define ESP_LOGI(...) fixture_log(__VA_ARGS__)
#define ESP_LOGW(...) fixture_log_warn(__VA_ARGS__)
#define ESP_LOGE(...) fixture_log(__VA_ARGS__)
#define CONFIG_TESLA_OTA_MANIFEST_URL "https://update.example/manifest.json"
#define CONFIG_TESLA_OTA_FIRMWARE_BASE_URL "https://update.example/"
#define TESLA_OTA_IMG_SUFFIX ""
extern "C" esp_err_t httpd_queue_work(void* server,void (*work)(void*),void* argument){
 CHECK(server==&fixture::http_server_marker&&work);
 ++fixture::queue_calls;
 if(fixture::queue_throw_before)throw std::bad_alloc();
 if(!fixture::queue_ok)return ESP_FAIL;
 CHECK(!fixture::queued_http_work);
 fixture::queued_http_work=work;fixture::queued_http_argument=argument;
 if(fixture::queue_throw_after)throw std::bad_alloc();
 if(fixture::queue_inline)work(argument); // Deliberately invalid SDK negative control only.
 return ESP_OK; // Faithful SDK seam: callback executes on the later server-loop turn.
}
void esp_restart();
esp_err_t httpd_req_async_handler_begin(httpd_req_t* req,httpd_req_t** out){
 if(!fixture::async_copy_ok)return ESP_ERR_NO_MEM;
 *out=new httpd_req_t(*req);++fixture::async_copies;return ESP_OK;
}
esp_err_t httpd_req_async_handler_complete(httpd_req_t* req){
 CHECK(req);delete req;++fixture::async_completions;return ESP_OK;
}
int httpd_req_to_sockfd(httpd_req_t*){return -1;}
int httpd_req_recv(httpd_req_t*,char* data,size_t n){
 ++fixture::upload_reads;
 if(fixture::upload_expire_at==static_cast<int>(fixture::upload_reads))fixture::now=300000;
 if(fixture::upload_flip_channel_at==static_cast<int>(fixture::upload_reads))ota_set_channel(tk::OtaChannel::Release);
 if(fixture::upload_throw_at==static_cast<int>(fixture::upload_reads)){
  if(fixture::upload_throw_bad_alloc)throw std::bad_alloc();
  throw std::runtime_error("upload transport throw");
 }
 if(fixture::upload_fail_at==static_cast<int>(fixture::upload_reads))return -1;
 const auto count=std::min({n,fixture::read_limit,fixture::upload_body.size()-fixture::upload_cursor});
 std::memcpy(data,fixture::upload_body.data()+fixture::upload_cursor,count);
 fixture::upload_cursor+=count;return static_cast<int>(count);
}
esp_err_t httpd_resp_set_type(httpd_req_t*,const char*){return ESP_OK;}
esp_err_t httpd_resp_set_status(httpd_req_t*,const char* status){fixture::upload_status=status;return ESP_OK;}
esp_err_t httpd_resp_sendstr(httpd_req_t*,const char* body){fixture::upload_reply=body;return ESP_OK;}
namespace tk {
std::size_t ota_recovery_required_bytes(OtaRecoveryUse use) noexcept {
 return ota_recovery_required_bytes_for(use,{fixture::entry_required,fixture::recovery_required});
}
}
tk::MqttOtaPauseResult mqtt_ha_pause_for_ota() noexcept {
 ++fixture::mqtt_ota_pause_calls;
 if(fixture::mqtt_ota_pause_mode==tk::MqttOtaPauseResult::Paused){
  fixture::mqtt_ota_paused.store(true,std::memory_order_release);
  if(fixture::mqtt_ota_pause_frees_to>fixture::entry_largest)
   fixture::entry_largest=fixture::mqtt_ota_pause_frees_to;
 }
 return fixture::mqtt_ota_pause_mode;
}
void mqtt_ha_resume_after_ota() noexcept {
 CHECK(fixture::mqtt_ota_paused.exchange(false,std::memory_order_acq_rel));
 ++fixture::mqtt_ota_resume_calls;
}
#include "ota_tls_adapter.generated.hpp"

void esp_restart(){
 ++fixture::restart_calls;
 CHECK((fixture::terminal_case=="commit"||fixture::terminal_case=="upload-commit")&&fixture::selectors==1&&fixture::ends==1);
 if(fixture::terminal_case=="upload-commit"){
  CHECK(fixture::async_copies==1&&fixture::async_completions==1);
  CHECK(fixture::upload_status=="200 OK"&&fixture::upload_reply.find("true")!=std::string::npos);
  CHECK(fixture::init_calls==0&&fixture::connects==0&&fixture::written_image==fixture::upload_body);
  const auto status=ota_get_status();
  CHECK(status.upload&&(status.available[0] == 0)&&!status.update_available&&status.target_pr==0);
 }
 CHECK(ota_is_busy()&&s_operation_gate.state()==tk::OtaIdentityGateState::Ota);
 CHECK(ota_get_status().state==OtaState::Done);
 if(fixture::mqtt_ota_pause_mode==tk::MqttOtaPauseResult::Paused){
  CHECK(fixture::mqtt_ota_paused.load()&&fixture::mqtt_ota_resume_calls==0);
 }
 // Exits only the disposable terminal-effect fixture; this is not a task-lifetime/LSan claim.
 std::cout<<"OTA terminal committed owner retained; checks "<<fixture::checks<<'\n'<<std::flush;
 std::_Exit(0);
}
// Only this native build defines the production transport's existing scheduling hook.
// The hook precedes publication, never follows Ack, and owns no OTA/status/gate effect.
namespace tk::ota {
void host_before_cleanup_publish(Job& job,std::uint32_t observed) noexcept {
 if(!fixture::cleanup_hook_armed.exchange(false))return;
 CHECK(!(observed&kRetired));fixture::cleanup_hook_entered=true;fixture::now=30000;
 const auto stop=std::chrono::steady_clock::now()+std::chrono::seconds(2);
 while(!job.retired()&&std::chrono::steady_clock::now()<stop)std::this_thread::yield();
 CHECK(job.retired());fixture::cleanup_hook_released=true;fixture::connection_ready.notify_all();
}
}
namespace fixture {
size_t entry_sample(){
 ++entry_heap_reads;CHECK(s_operation_gate.state()==tk::OtaIdentityGateState::Ota);
 CHECK(!http_request_live); // Parser scratch must be gone at deferred policy sampling.
 if(throw_entry_sample)throw std::bad_alloc();
 return entry_largest;
}
void check_status_owner(){
 if(require_error_owner)CHECK(s_operation_gate.state()==tk::OtaIdentityGateState::Ota);
}
void check_writer_owner(){
 CHECK(ota_is_busy()&&s_operation_gate.state()==tk::OtaIdentityGateState::Ota);
 CHECK(!network_thread);
}
void check_effect_admission(){
 check_writer_owner();CHECK(!reject_late_effect||now.load()<30000);
}
[[noreturn]] void check_uncertain_terminal(){
 if(terminal_case=="upload-abort-uncertain"){
  CHECK(restart_calls==0&&ota_is_busy());
  CHECK(s_operation_gate.state()==tk::OtaIdentityGateState::Ota&&ota_get_status().state==OtaState::Error);
  CHECK(ota_get_status().upload);
  CHECK(s_operation.load()&&!s_operation.load()->coordinator.writer_lease_released());
  CHECK(s_operation.load()->coordinator.outcome()==tk::ota::Outcome::WriterUncertain);
  CHECK(async_copies==1&&async_completions==1&&init_calls==0&&upload_status=="400 Bad Request");
  CHECK(upload_reply.find("\"outcome\":\"unknown\"")!=std::string::npos);
  CHECK(std::string_view(ota_get_status().message.data())=="upload uncertain; do not retry");
  std::_Exit(0);
 }
 CHECK(selectors==1&&ends==1&&restart_calls==0&&ota_is_busy());
 CHECK(s_operation_gate.state()==tk::OtaIdentityGateState::Ota&&ota_get_status().state==OtaState::Error);
 CHECK(s_operation.load()&&!s_operation.load()->coordinator.writer_lease_released());
 if(terminal_case=="upload-uncertain"){
  CHECK(async_copies==1&&async_completions==1&&init_calls==0);
  CHECK(upload_reply.find("\"outcome\":\"unknown\"")!=std::string::npos);
  CHECK(std::string_view(ota_get_status().message.data())=="upload uncertain; do not retry");
 }
 std::cout<<"OTA uncertain selection parked with owner retained; checks "<<checks<<'\n'<<std::flush;
 std::_Exit(0); // Separate irreversible-effect fixture, not leak/task-reclamation proof.
}
void clean_previous(){
 join_worker();
 if(auto* p=s_operation.load()){
  CHECK(p->coordinator_done.load()&&p->coordinator.can_reclaim());
  CHECK(s_operation_gate.try_begin(tk::OtaIdentityGateState::Ota));
  CHECK(reclaim_finished_operation());finish_operation(tk::OtaIdentityGateState::Ota);
 }
 CHECK(!ota_is_busy());
}
void reset(std::initializer_list<size_t> samples={65536}){
 clean_previous();now=0;largest_samples=samples;largest_cursor=0;recovery_required=tk::kOtaTlsRecordCapacityB;
 entry_required=tk::kOtaRecoveryEntryRequiredB;entry_largest=65536;entry_heap_reads=0;
 {std::lock_guard<std::mutex> lock(memory_records_mutex);memory_records.clear();}
 info_calls=0;warn_calls=0;throw_memory_log=throw_memory_sample=false;
 mqtt_ota_pause_mode=tk::MqttOtaPauseResult::NotNeeded;mqtt_ota_pause_frees_to=0;
 mqtt_ota_pause_calls=0;mqtt_ota_resume_calls=0;mqtt_ota_paused=false;
 delivered_bytes=header_end_bytes=0;read_limit=71;
 init_calls=connects=destroys=reads=deletes=0;begins=writes=ends=selectors=aborts=restart_calls=0;
 init_null=false;connect_ok=create_ok=lock_ok=true;throw_create=false;fail_body_reserve=false;fail_nothrow_alloc=false;fail_body_alloc_countdown=0;
 cleanup_hook_armed=cleanup_hook_entered=cleanup_hook_released=false;
 worker_returned=worker_paused_after_cleanup=false;
 changelog_destroy_fails=jump_image_clock=image_clock_jumped=reject_late_effect=raw_handle_live=false;
 raw_write_error_at=0;raw_write_error=ESP_OK;
 sdk_state=ESP_OTA_IMG_VALID;queries=0;selected_task=nullptr;selected_argument=nullptr;
 queued_http_work=nullptr;queued_http_argument=nullptr;queue_calls=0;
 queue_ok=true;queue_throw_before=queue_throw_after=queue_inline=http_request_live=throw_entry_sample=require_error_owner=false;
 hold_connect=release_connect=connect_entered=hold_image_read=image_read_entered=false;changelog_status=200;raw_end_error=raw_select_error=raw_abort_error=ESP_OK;
 image_version="1.6.3";image_mutation=0;extra_header.clear();redirect_locations.clear();requested_requests.clear();
 inactive={ESP_PARTITION_TYPE_APP,0,0x20000,0x1f0000};
 retained_idf="v6.1";candidate_idf="v6.1.1";boot_desc_result=ESP_OK;CHECK(!boot_mapped);
 manifest=selected_manifest("1.6.3");changelog="{\"version\":\"1.6.3\",\"changelog\":\"A change\"}";
 std::snprintf(running_description.version,sizeof(running_description.version),"1.6.2");
 ota_set_channel(tk::OtaChannel::Release);
 async_copy_ok=true;async_copies=async_completions=upload_reads=0;upload_cursor=0;upload_fail_at=-1;upload_throw_at=-1;upload_throw_bad_alloc=false;upload_flip_channel_at=-1;
 upload_expire_at=-1;upload_expire_on_end=false;
 upload_body.clear();upload_reply.clear();upload_status.clear();written_image.clear();
}
void run_selected(){CHECK(selected_task);auto task=selected_task;auto* arg=selected_argument;selected_task=nullptr;task(arg);}
std::string confirmed_offer;
void reset_for_image(std::initializer_list<size_t> samples={65536},unsigned pr=0){
 reset();
 if(pr){manifest=selected_manifest("1.6.3-PR-"+std::to_string(pr));changelog="{}";}
 const auto result=ota_check(pr);join_worker();CHECK(result.ok&&result.update_available);
 const auto status=ota_get_status();CHECK(status.offer_id[0]);confirmed_offer=status.offer_id.data();
 reset(samples); // Reset passive effect counters only; channel/offer state remains production-owned.
 CHECK(ota_get_status().offer_id.data()==confirmed_offer);
}
tk::OtaStartResult start_confirmed(unsigned pr=0){return ota_start(pr,confirmed_offer);}
void upload_checks(){
 using R=tk::OtaStartResult;
 reset();httpd_req_t req{&http_server_marker,1024};bool handed=false;
 CHECK(ota_upload_start(&req,handed)==R::Unavailable&&!handed&&queries==0);
 for(const auto state:{ESP_OTA_IMG_PENDING_VERIFY,ESP_OTA_IMG_INVALID}){
  reset();ota_set_channel(tk::OtaChannel::Dev);sdk_state=state;
  CHECK(ota_upload_start(&req,handed)!=R::Started&&!handed&&async_copies==0);
  CHECK(!ota_is_busy()&&begins==0);
 }
 reset();ota_set_channel(tk::OtaChannel::Dev);entry_largest=1;
 CHECK(ota_upload_start(&req,handed)==R::NoMemory&&!handed&&!ota_is_busy());
 CHECK(ota_get_status().state==OtaState::Error&&ota_get_status().channel==tk::OtaChannel::Dev&&ota_get_status().upload);
 // A feed check refused before publishing its start still owns its error record.
 ota_set_channel(tk::OtaChannel::Release);
 CHECK(ota_check_start(42)==R::NoMemory&&!ota_is_busy());
 const auto check_error=ota_get_status();
 CHECK(check_error.state==OtaState::Error&&check_error.channel==tk::OtaChannel::Release);
 CHECK(!check_error.upload&&check_error.target_pr==42&&!check_error.update_available);
 CHECK(begins==0&&writes==0&&selectors==0);
 reset();ota_set_channel(tk::OtaChannel::Dev);async_copy_ok=false;
 CHECK(ota_upload_start(&req,handed)==R::NoMemory&&!handed&&!ota_is_busy()&&async_copies==0);
 CHECK(ota_get_status().state==OtaState::Error&&ota_get_status().channel==tk::OtaChannel::Dev);
 reset();ota_set_channel(tk::OtaChannel::Dev);create_ok=false;
 CHECK(ota_upload_start(&req,handed)==R::InternalError&&handed&&!ota_is_busy());
 CHECK(async_copies==1&&async_completions==1&&begins==0);
 CHECK(upload_status=="500 Internal Server Error");
 CHECK(ota_get_status().upload);
 // A fresh page and an old checked PR offer must see the same upload-only snapshot.
 for(bool checked:{false,true}){
  reset();publish_check_status(OtaStatusPod{});
  if(checked){
   manifest=selected_manifest("1.6.3-PR-42");
   changelog="{\"version\":\"1.6.3-PR-42\",\"changelog\":\"Old feed notes\"}";
   const auto result=ota_check(42);join_worker();
   CHECK(result.ok&&result.update_available);
   const auto status=ota_get_status();
   CHECK(!status.upload&&status.update_available&&status.target_pr==42&&!(status.available[0] == 0));
   char notes[64];size_t len=0;CHECK(ota_get_changelog(notes,sizeof(notes),len)&&len>0);
  }
  ota_set_channel(tk::OtaChannel::Dev);upload_body=image_body();upload_fail_at=10;
  const int old_connects=connects.load();
  CHECK(ota_upload_start(&req,handed)==R::Started&&handed);
  const auto status=ota_get_status();
  CHECK(status.upload&&status.state==OtaState::Downloading);
  CHECK((status.available[0] == 0)&&!status.update_available&&status.target_pr==0);
  char notes[64];size_t len=99;CHECK(!ota_get_changelog(notes,sizeof(notes),len)&&len==0);
  run_selected();
  CHECK(ota_get_status().state==OtaState::Error&&ota_get_status().upload);
  CHECK((ota_get_status().available[0] == 0)&&!ota_get_status().update_available);
  CHECK(connects==old_connects&&async_completions==1&&!ota_is_busy());
  manifest=selected_manifest("1.6.3");changelog="{\"version\":\"1.6.3\",\"changelog\":\"Feed notes\"}";
  ota_set_channel(tk::OtaChannel::Release);
  CHECK(ota_check(0).ok);join_worker();
  CHECK(!ota_get_status().upload&&ota_get_status().update_available);
 }
 for(int scenario=0;scenario<11;++scenario){
  reset();ota_set_channel(tk::OtaChannel::Dev);upload_body=image_body();
  if(scenario==0)upload_body[0]=0; // invalid image before the first flash effect
  if(scenario==1)raw_end_error=ESP_ERR_OTA_VALIDATE_FAILED; // invalid signature
  if(scenario==2)upload_fail_at=10; // interrupted after a live raw handle
  if(scenario==3)upload_body.resize(700); // Content-Length exceeds received bytes
  if(scenario==4){image_version="1.5.0";upload_body=image_body();}
  if(scenario==5)inactive.address=0x9000; // NVS is never a writable upload target
  if(scenario==8)upload_expire_at=15; // The final read cannot renew the original deadline.
  if(scenario==9)upload_expire_on_end=true; // Expiry during verification cannot select boot.
  if(scenario==10){ // A trusted signer does not make a different project eligible.
   esp_app_desc_t desc{};const size_t offset=sizeof(esp_image_header_t)+sizeof(esp_image_segment_header_t);
   std::memcpy(&desc,upload_body.data()+offset,sizeof(desc));
   std::snprintf(desc.project_name,sizeof(desc.project_name),"other-project");
   std::memcpy(upload_body.data()+offset,&desc,sizeof(desc));
  }
  CHECK(ota_upload_start(&req,handed)==R::Started&&handed&&ota_is_updating());
  bool other=false;CHECK(ota_upload_start(&req,other)==R::Busy&&!other);
  CHECK(ota_start(0)==R::Busy&&ota_check_start(0)==R::Busy);
  if(scenario==6)ota_set_channel(tk::OtaChannel::Release);
  if(scenario==7)ota_request_heap_abort();
  run_selected();
  CHECK(!ota_is_busy()&&!raw_handle_live&&async_completions==1);
  CHECK(selectors==0&&restart_calls==0&&init_calls==0&&connects==0);
  CHECK(upload_status=="400 Bad Request"&&ota_get_status().state==OtaState::Error);
  // An error names the captured upload source even after a later Release setting.
  CHECK(ota_get_status().channel==tk::OtaChannel::Dev&&ota_get_status().upload);
  CHECK(ota_get_status().configured_channel==(scenario==6?tk::OtaChannel::Release:tk::OtaChannel::Dev));
  if(scenario==0||scenario==4||scenario==5||scenario==6||scenario==7)CHECK(begins==0);
  if(scenario==1){CHECK(ends==1&&aborts==0);CHECK(std::string_view(ota_get_status().message.data())=="upload validation failed");}
  if(scenario==2||scenario==3)CHECK(aborts==1);
  if(scenario==2)CHECK(std::string_view(ota_get_status().message.data())=="upload interrupted");
  if(scenario==6)CHECK(std::string_view(ota_get_status().message.data())=="upload refused");
  if(scenario==7)CHECK(std::string_view(ota_get_status().message.data())=="update deadline reached");
  if(scenario==8){CHECK(aborts==1&&ends==0);CHECK(std::string_view(ota_get_status().message.data())=="update deadline reached");}
  if(scenario==9){CHECK(aborts==0&&ends==1);CHECK(std::string_view(ota_get_status().message.data())=="update deadline reached");}
  if(scenario==10)CHECK(begins==0);
 }
 // Direct upload preserves NoMemory, Deadline, WriterUncertain, and catch outcomes distinctly.
 for(bool on_end:{false,true}){
  reset();ota_set_channel(tk::OtaChannel::Dev);upload_body=image_body();
  if(on_end)raw_end_error=ESP_ERR_NO_MEM;
  else{raw_write_error_at=1;raw_write_error=ESP_ERR_NO_MEM;}
  CHECK(ota_upload_start(&req,handed)==R::Started&&handed);run_selected();
  CHECK(!ota_is_busy()&&!raw_handle_live&&async_completions==1&&upload_status=="400 Bad Request");
  CHECK(ota_get_status().state==OtaState::Error&&ota_get_status().upload);
  CHECK(std::string_view(ota_get_status().message.data())==kOtaNoMemory);
  CHECK(aborts==int(!on_end)&&ends==int(on_end)&&selectors==0);
 }
 for(bool bad_alloc:{true,false}){
  reset();ota_set_channel(tk::OtaChannel::Dev);upload_body=image_body();
  upload_throw_at=10;upload_throw_bad_alloc=bad_alloc;
  CHECK(ota_upload_start(&req,handed)==R::Started&&handed);run_selected();
  CHECK(!ota_is_busy()&&!raw_handle_live&&async_completions==1&&upload_status=="400 Bad Request");
  CHECK(ota_get_status().state==OtaState::Error&&ota_get_status().upload);
  CHECK(std::string_view(ota_get_status().message.data())==(bad_alloc?kOtaNoMemory:"update operation failed unexpectedly"));
  CHECK(aborts==1&&ends==0&&selectors==0);
 }
 {
  reset();ota_set_channel(tk::OtaChannel::Dev);upload_body=image_body();
  upload_flip_channel_at=10;
  CHECK(ota_upload_start(&req,handed)==R::Started&&handed);run_selected();
  CHECK(!ota_is_busy()&&!raw_handle_live&&async_completions==1&&upload_status=="400 Bad Request");
  CHECK(ota_get_status().state==OtaState::Error&&ota_get_status().upload);
  CHECK(std::string_view(ota_get_status().message.data())=="upload aborted");
  CHECK(aborts==1&&ends==0&&selectors==0);
 }
 // Allocation failure of OtaOperation returns Result::NoMemory (HTTP 503) and cleans up gate.
 reset();ota_set_channel(tk::OtaChannel::Dev);fail_nothrow_alloc=true;
 CHECK(ota_upload_start(&req,handed)==R::NoMemory&&!handed&&!ota_is_busy()&&async_copies==0);
 CHECK(ota_get_status().state==OtaState::Error&&ota_get_status().upload&&ota_get_status().channel==tk::OtaChannel::Dev);
 CHECK(std::string_view(ota_get_status().message.data())==kOtaNoMemory&&!s_operation.load());
 CHECK(s_operation_gate.state()==tk::OtaIdentityGateState::Idle);
 reset();fail_nothrow_alloc=true;
 CHECK(ota_check_start(42)==R::NoMemory&&!ota_is_busy());
 CHECK(ota_get_status().state==OtaState::Error&&!ota_get_status().upload&&ota_get_status().target_pr==42);
 CHECK(std::string_view(ota_get_status().message.data())==kOtaNoMemory&&!s_operation.load());
 CHECK(s_operation_gate.state()==tk::OtaIdentityGateState::Idle);
 reset_for_image();fail_nothrow_alloc=true;
 CHECK(start_confirmed()==R::NoMemory&&!ota_is_busy());
 CHECK(ota_get_status().state==OtaState::Error&&!ota_get_status().upload&&!ota_get_status().update_available);
 CHECK(std::string_view(ota_get_status().message.data())==kOtaNoMemory&&!s_operation.load());
 CHECK(s_operation_gate.state()==tk::OtaIdentityGateState::Idle);
 // Outcome helpers and non-clobbering terminal cancellation guard.
 CHECK(std::string_view(upload_error_message(tk::ota::Outcome::WriterUncertain,"fallback"))=="upload uncertain; do not retry");
 CHECK(std::string_view(upload_error_message(tk::ota::Outcome::NoMemory,"fallback"))==kOtaNoMemory);
 CHECK(std::string_view(upload_error_message(tk::ota::Outcome::Deadline,"fallback"))=="update deadline reached");
 CHECK(std::string_view(upload_error_message(tk::ota::Outcome::NetworkError,"fallback"))=="fallback");
 CHECK(std::string_view(coordinator_error_message(tk::ota::Outcome::WriterUncertain,false,false,"fallback"))=="update outcome is uncertain");
 CHECK(std::string_view(coordinator_error_message(tk::ota::Outcome::Deadline,false,true,"fallback"))=="update check deadline reached");
 {
  reset();ota_set_channel(tk::OtaChannel::Dev);upload_body=image_body();
  raw_write_error_at=1;raw_write_error=ESP_ERR_NO_MEM;
  CHECK(ota_upload_start(&req,handed)==R::Started&&handed);
  auto* op=s_operation.load();CHECK(op);
  op->coordinator.cancel(tk::ota::Outcome::NoMemory);
  cancel_coordinator_if_active(op->coordinator,tk::ota::Outcome::NetworkError);
  CHECK(op->coordinator.outcome()==tk::ota::Outcome::NoMemory);
  run_selected();
 }
 // Failed abort during upload/catch turns outcome into WriterUncertain and must not be overwritten.
 for(int uncertain_mode=0;uncertain_mode<4;++uncertain_mode){
  reset();ota_set_channel(tk::OtaChannel::Dev);upload_body=image_body();raw_abort_error=ESP_FAIL;
  if(uncertain_mode==0)upload_fail_at=10;
  else if(uncertain_mode==1)upload_expire_at=15;
  else if(uncertain_mode==2){upload_throw_at=10;upload_throw_bad_alloc=true;}
  else{upload_throw_at=10;upload_throw_bad_alloc=false;}
  std::cout<<std::flush;std::cerr<<std::flush;
  const pid_t pid=fork();
  CHECK(pid>=0);
  if(pid==0){
   terminal_case="upload-abort-uncertain";
   CHECK(ota_upload_start(&req,handed)==R::Started&&handed);
   run_selected();
   CHECK(false);
  }
  int status=0;CHECK(waitpid(pid,&status,0)==pid);
  CHECK(WIFEXITED(status)&&WEXITSTATUS(status)==0);
 }
}
void run_queued_http(){
 CHECK(queued_http_work);auto work=queued_http_work;void* argument=queued_http_argument;
 queued_http_work=nullptr;queued_http_argument=nullptr;work(argument);
}
// Pre-coordinator errors keep the captured Dev source; Release is the zero default.
void dev_source_error_checks(){
 auto dev_error=[](std::string_view message){
  const auto status=ota_get_status();
  CHECK(status.state==OtaState::Error&&status.channel==tk::OtaChannel::Dev);
  CHECK(status.configured_channel==tk::OtaChannel::Dev&&!status.update_available&&!status.offer_changed);
  CHECK(std::string_view(status.message.data())==message&&!ota_is_busy()&&begins==0&&selectors==0);
 };
 reset();ota_set_channel(tk::OtaChannel::Dev);http_request_live=true;entry_largest=55295;
 CHECK(ota_check_start_after_http(0,&http_server_marker)==tk::OtaStartResult::Started);
 http_request_live=false;run_queued_http();dev_error(kOtaNoMemory);
 reset();ota_set_channel(tk::OtaChannel::Dev);queue_ok=false;
 CHECK(ota_check_start_after_http(0,&http_server_marker)==tk::OtaStartResult::Unavailable);
 dev_error(tk::ota_start_reason(tk::OtaStartResult::Unavailable,true));
 reset();ota_set_channel(tk::OtaChannel::Dev);now=50;
 CHECK(ota_check_start_after_http(0,&http_server_marker)==tk::OtaStartResult::Started);
 now=operation_budget(50,false).deadline();run_queued_http();dev_error("update deadline reached during setup");
 reset();ota_set_channel(tk::OtaChannel::Dev);entry_largest=1;
 CHECK(ota_check_start(0)==tk::OtaStartResult::NoMemory);dev_error(kOtaNoMemory);
 reset();ota_set_channel(tk::OtaChannel::Dev);create_ok=false;
 CHECK(ota_check_start(0)==tk::OtaStartResult::InternalError);dev_error("could not start OTA coordinator task");
 // Client B's later Release setting cannot rename A's captured Dev source at deferred admission.
 auto moved_error=[](std::string_view message){
  const auto status=ota_get_status();
  CHECK(status.state==OtaState::Error&&status.channel==tk::OtaChannel::Dev);
  CHECK(status.configured_channel==tk::OtaChannel::Release&&!status.update_available&&!status.offer_changed);
  CHECK(std::string_view(status.message.data())==message&&!ota_is_busy()&&begins==0&&selectors==0);
 };
 reset();ota_set_channel(tk::OtaChannel::Dev);http_request_live=true;entry_largest=55295;
 CHECK(ota_check_start_after_http(0,&http_server_marker)==tk::OtaStartResult::Started);
 http_request_live=false;ota_set_channel(tk::OtaChannel::Release);run_queued_http();moved_error(kOtaNoMemory);
 reset();ota_set_channel(tk::OtaChannel::Dev);now=50;
 CHECK(ota_check_start_after_http(0,&http_server_marker)==tk::OtaStartResult::Started);
 ota_set_channel(tk::OtaChannel::Release);now=operation_budget(50,false).deadline();run_queued_http();
 moved_error("update deadline reached during setup");
 reset();ota_set_channel(tk::OtaChannel::Dev);http_request_live=true;entry_largest=55295;
 CHECK(ota_check_start_after_http(0,&http_server_marker)==tk::OtaStartResult::Started);
 http_request_live=false;entry_largest=61440;create_ok=false;ota_set_channel(tk::OtaChannel::Release);
 run_queued_http();moved_error("could not start OTA coordinator task");
 reset();
}
void deferred_http_checks(){
 reset();now=100;http_request_live=true;entry_largest=55295;
 manifest=selected_manifest("1.6.3-PR-400");
 changelog="{\"version\":\"1.6.3-PR-400\",\"changelog\":\"A change\"}";
 CHECK(ota_check_start_after_http(400,&http_server_marker)==tk::OtaStartResult::Started);
 CHECK(queue_calls==1&&queued_http_work&&entry_heap_reads==0&&!s_operation.load());
 CHECK(!selected_task&&init_calls==0&&ota_is_busy()&&!ota_is_updating());
 CHECK(ota_get_status().state==OtaState::Checking&&s_operation_gate.state()==tk::OtaIdentityGateState::Ota);
 CHECK(ota_check_start(0)==tk::OtaStartResult::Busy&&ota_start(0)==tk::OtaStartResult::Busy);
 CHECK(queries==0&&entry_heap_reads==0);
 auto stale_work=queued_http_work;void* stale_argument=queued_http_argument;
 const auto original_deadline=operation_budget(100,false).deadline();
 ota_set_channel(tk::OtaChannel::Dev); // A later setting cannot rewrite the captured request.
 http_request_live=false;entry_largest=61440;now=1234;run_queued_http();
 CHECK(entry_heap_reads==1&&selected_task&&s_operation.load());
 CHECK(s_operation.load()->job.started_ms==100&&s_operation.load()->budget.deadline()==original_deadline);
 CHECK(s_operation.load()->target_pr==400&&s_operation.load()->channel==tk::OtaChannel::Release);
 auto coordinator=selected_task;stale_work(stale_argument);
 CHECK(selected_task==coordinator&&entry_heap_reads==1); // Duplicate callback is not a new job.
 run_selected();join_worker();CHECK(!ota_is_busy()&&!s_operation.load()&&connects==2&&begins==0&&writes==0&&selectors==0);
 // The completed captured Release result keeps its own source and is no offer under Dev.
 const auto published=ota_get_status();
 CHECK(published.state==OtaState::Error&&!published.update_available&&published.available[0]==0);
 CHECK(published.channel==tk::OtaChannel::Release&&published.configured_channel==tk::OtaChannel::Dev);
 CHECK(published.target_pr==400&&published.offer_id[0]==0&&published.image_bytes==0&&!published.offer_changed);
 CHECK(std::string_view(published.message.data())=="update channel changed; check again");
 {char notes[64];size_t len=99;CHECK(!ota_get_changelog(notes,sizeof(notes),len)&&len==0);}

 // A reused static capture does not authorize a callback from the previous ticket.
 reset();http_request_live=true;entry_largest=55295;
 CHECK(ota_check_start_after_http(0,&http_server_marker)==tk::OtaStartResult::Started);
 CHECK(queued_http_argument!=stale_argument&&entry_heap_reads==0);
 stale_work(stale_argument);stale_work(nullptr);
 stale_work(reinterpret_cast<void*>(static_cast<std::uintptr_t>(kDeferredTicketLimit)));
 if constexpr(sizeof(std::uintptr_t)>sizeof(uint32_t))
  stale_work(reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(queued_http_argument)|(std::uintptr_t{1}<<32)));
 CHECK(queued_http_work&&ota_is_busy()&&!s_operation.load()&&entry_heap_reads==0);
 http_request_live=false;entry_largest=61440;run_queued_http();run_selected();join_worker();
 CHECK(!ota_is_busy()&&!s_operation.load()&&connects==2&&begins==0&&selectors==0);

 // Moving the reference is not permission to lower the actual post-cleanup screen.
 reset();http_request_live=true;entry_largest=55295;
 CHECK(ota_check_start_after_http(0,&http_server_marker)==tk::OtaStartResult::Started);
 CHECK(entry_heap_reads==0);http_request_live=false;run_queued_http();
 CHECK(entry_heap_reads==1&&!selected_task&&!s_operation.load()&&init_calls==0&&!ota_is_busy());
 CHECK(std::string_view(ota_get_status().message.data())==kOtaNoMemory&&!ota_get_status().update_available);

 // A warm S3 on a bisected 57344 B block passes deferred admission and reclaims promptly.
 reset();http_request_live=true;entry_largest=57344;
 CHECK(ota_check_start_after_http(0,&http_server_marker)==tk::OtaStartResult::Started);
 http_request_live=false;run_queued_http();
 CHECK(entry_heap_reads==1&&selected_task&&s_operation.load());
 run_selected();join_worker();
 CHECK(!ota_is_busy()&&!s_operation.load()&&ota_get_status().update_available&&connects==2);

 reset();queue_ok=false;http_request_live=true;
 CHECK(ota_check_start_after_http(0,&http_server_marker)==tk::OtaStartResult::Unavailable);
 CHECK(queue_calls==1&&!queued_http_work&&!ota_is_busy()&&entry_heap_reads==0&&!s_operation.load());
 CHECK(ota_get_status().state==OtaState::Error&&s_operation_gate.state()==tk::OtaIdentityGateState::Idle);
 http_request_live=false;
 reset();CHECK(ota_check_start_after_http(0,nullptr)==tk::OtaStartResult::Unavailable);
 CHECK(queue_calls==0&&!ota_is_busy()&&entry_heap_reads==0);

 reset();now=50;http_request_live=true;
 const auto deadline=operation_budget(50,false).deadline();
 CHECK(ota_check_start_after_http(0,&http_server_marker)==tk::OtaStartResult::Started);
 http_request_live=false;now=deadline;run_queued_http();
 CHECK(entry_heap_reads==0&&!selected_task&&!s_operation.load()&&init_calls==0&&!ota_is_busy());
 CHECK(ota_get_status().state==OtaState::Error&&std::string_view(ota_get_status().message.data()).find("deadline")!=std::string::npos);

 reset();http_request_live=true;
 CHECK(ota_check_start_after_http(0,&http_server_marker)==tk::OtaStartResult::Started);
 ota_request_heap_abort();CHECK(ota_check_start(0)==tk::OtaStartResult::Busy);
 CHECK(s_heap_abort_requested.load());http_request_live=false;run_queued_http();
 CHECK(entry_heap_reads==0&&!selected_task&&init_calls==0&&!ota_is_busy());

 // Submission may have succeeded before throwing. Revoke its nonreused ticket before release;
 // the late callback must remain inert even after a successor reserves a different ticket.
 for(bool submitted:{false,true}){
  reset();queue_throw_before=!submitted;queue_throw_after=submitted;http_request_live=true;
  CHECK(ota_check_start_after_http(0,&http_server_marker)==tk::OtaStartResult::InternalError);
  CHECK(!ota_is_busy()&&entry_heap_reads==0&&!s_operation.load()&&s_deferred_check.ticket==0);
  CHECK((queued_http_work!=nullptr)==submitted);
  auto revoked_work=queued_http_work;auto revoked_argument=queued_http_argument;
  queued_http_work=nullptr;queued_http_argument=nullptr;queue_throw_before=queue_throw_after=false;
  CHECK(ota_check_start_after_http(0,&http_server_marker)==tk::OtaStartResult::Started);
  CHECK(queued_http_argument!=revoked_argument);
  if(revoked_work)revoked_work(revoked_argument);
  CHECK(ota_is_busy()&&entry_heap_reads==0&&!s_operation.load());
  http_request_live=false;run_queued_http();run_selected();join_worker();
  CHECK(!ota_is_busy()&&connects==2&&begins==0&&selectors==0);
 }

 // A throwing diagnostic/allocator in the actual callback is contained by the shared setup.
 reset();CHECK(ota_check_start_after_http(0,&http_server_marker)==tk::OtaStartResult::Started);
 throw_entry_sample=true;require_error_owner=true;run_queued_http();
 throw_entry_sample=require_error_owner=false;
 CHECK(!ota_is_busy()&&!selected_task&&init_calls==0&&ota_get_status().state==OtaState::Error);

 reset();const auto serial=s_deferred_serial;s_deferred_serial=kDeferredTicketLimit-1;
 CHECK(ota_check_start_after_http(0,&http_server_marker)==tk::OtaStartResult::Unavailable);
 CHECK(!queued_http_work&&!ota_is_busy()&&queue_calls==0&&entry_heap_reads==0);
 s_deferred_serial=serial; // Test-only injection; production never wraps or rewinds a ticket.
}
void memory_checks(){
 for(auto samples:{std::vector<size_t>{18444},{65536,18444},{65536,65536,18444},{65536,65536,65536,18444}}){
  reset();largest_samples=samples;const auto r=ota_check(0);join_worker();
  CHECK(!r.ok&&!r.update_available&&std::string_view(r.reason)==kOtaNoMemory&&begins==0&&selectors==0);
  CHECK(connects<=1&&destroys==init_calls); // pre-init refusal needs no cleanup; init-null is separate.
 }
 reset({18444});CHECK(ota_check_start(400)==tk::OtaStartResult::Started);run_selected();join_worker();
 CHECK(std::string_view(ota_get_status().message.data())==kOtaNoMemory&&!ota_get_status().update_available&&init_calls==0);
 reset({65536,18444});auto r=ota_check(0);join_worker();CHECK(!r.ok&&init_calls==1&&connects==0&&destroys==1);
 reset();init_null=true;r=ota_check(0);join_worker();CHECK(!r.ok&&std::string_view(r.reason)==kOtaNoMemory&&connects==0&&destroys==0);
 reset();connect_ok=false;r=ota_check(0);join_worker();CHECK(!r.ok&&std::string_view(r.reason)!="not enough memory for update");
 reset();fail_body_reserve=true;r=ota_check(0);join_worker();CHECK(!r.ok&&std::string_view(r.reason)==kOtaNoMemory&&init_calls==0);
 reset();changelog_status=404;r=ota_check(0);join_worker();CHECK(r.ok&&r.update_available&&connects==2);
 reset();r=ota_check(0);join_worker();CHECK(r.ok&&std::string_view(r.current.data())=="1.6.2"&&std::string_view(r.available.data())=="1.6.3"&&r.update_available);
}
void manifest_lifetime_checks(){
 reset();
 manifest=selected_manifest();manifest.pop_back();manifest+=",\"parts\":[";
 for(unsigned i=0;i<16;++i){
  if(i)manifest+=',';
  manifest+="{\"path\":\"part-"+std::to_string(i)+".bin\",\"size\":1024,\"sha256\":\""+std::string(64,'a')+"\"}";
 }
 manifest+="]}";
 live_manifest_allocations=manifest_allocations=body_allocations=0;
 body_allocation_events.fill({});
 cJSON_Hooks hooks{tracked_json_allocate,tracked_json_release};
 cJSON_InitHooks(&hooks);
 track_manifest_lifetime=true;
 const auto result=ota_check(0);join_worker();
 track_manifest_lifetime=false;
 CHECK(result.ok&&result.update_available&&std::string_view(result.available.data())=="1.6.3");
 CHECK(manifest_allocations>=64&&live_manifest_allocations==0&&body_allocations==2);
 CHECK(body_allocation_events[0].size>=4096&&body_allocation_events[0].size<4608);
 CHECK(body_allocation_events[0].init_calls==0&&body_allocation_events[0].destroys==0);
 CHECK(body_allocation_events[1].size>=1536&&body_allocation_events[1].size<=2064);
 CHECK(body_allocation_events[1].init_calls==1&&body_allocation_events[1].destroys==1);
 CHECK(connects==2&&begins==0&&writes==0&&selectors==0);

 // Realistic 4-target (~3000 B >= 2991 B) build-pages manifest + <=1025 B changelog:
 // must allocate body once before TLS and perform zero reallocations during TLS.
 reset();
 {
  const auto image=image_body();tk::ota::Digest digest{};
  CHECK(tk::ota::sha256(image.data(),image.size(),digest)==PSA_SUCCESS);
  constexpr char hex[]="0123456789abcdef";std::string hash;
  for(auto b:digest){hash+=hex[b>>4];hash+=hex[b&15];}
  const std::array<const char*,4> suffixes{{"esp32","esp32s3","esp32c3","esp32c6"}};
  const std::array<const char*,4> families{{"ESP32","ESP32-S3","ESP32-C3","ESP32-C6"}};
  manifest="{\n  \"name\": \"tesla-key-esp32\",\n  \"layoutVersion\": 2,\n  \"sourceSha\": \""+std::string(40,'b')+"\",\n"
           "  \"version\": \"1.6.3\",\n  \"new_install_prompt_erase\": true,\n  \"builds\": [\n";
  for(size_t t=0;t<suffixes.size();++t){
   if(t)manifest+=",\n";
   const std::string app_bin=std::string("tesla-key-esp32")+
     (std::strcmp(suffixes[t],"esp32")==0?"":std::string("-")+suffixes[t])+".bin";
   manifest+="    {\n      \"chipFamily\": \""+std::string(families[t])+"\",\n      \"parts\": [\n"+
     "        { \"path\": \"bootloader-"+std::string(suffixes[t])+".bin\", \"offset\": 4096, \"size\": 24576, \"sha256\": \""+std::string(64,'c')+"\" },\n"+
     "        { \"path\": \"partition-table-"+std::string(suffixes[t])+".bin\", \"offset\": 32768, \"size\": 3072, \"sha256\": \""+std::string(64,'d')+"\" },\n"+
     "        { \"path\": \""+app_bin+"\", \"offset\": 131072, \"size\": "+std::to_string(image.size())+", \"sha256\": \""+hash+"\" },\n"+
     "        { \"path\": \"ota_data_initial-"+std::string(suffixes[t])+".bin\", \"offset\": 61440, \"size\": 8192, \"sha256\": \""+std::string(64,'e')+"\" }\n"+
     "      ]\n    }";
  }
  manifest+="\n  ]\n}\n";
  CHECK(manifest.size()>=2991&&manifest.size()<4096);
  changelog="{\"version\":\"1.6.3\",\"changelog\":[\""+std::string(900,'n')+"\"]}";
  CHECK(changelog.size()<=1025);
 }
 live_manifest_allocations=manifest_allocations=body_allocations=0;
 body_allocation_events.fill({});
 track_manifest_lifetime=true;
 const auto four_target=ota_check(0);join_worker();
 track_manifest_lifetime=false;
 CHECK(four_target.ok&&four_target.update_available&&!s_operation.load());
 CHECK(std::string_view(four_target.available.data())=="1.6.3");
 CHECK(live_manifest_allocations==0&&body_allocations==2);
 CHECK(body_allocation_events[0].size>=4096&&body_allocation_events[0].size<4608);
 CHECK(body_allocation_events[0].init_calls==0&&body_allocation_events[0].destroys==0);
 CHECK(body_allocation_events[1].size>=1536&&body_allocation_events[1].size<=2064);
 CHECK(body_allocation_events[1].init_calls==1&&body_allocation_events[1].destroys==1);
 CHECK(connects==2&&begins==0&&writes==0&&selectors==0);
 cJSON_InitHooks(nullptr);
}
void recovery_policy_checks(){
 for(size_t observed:{size_t(12344),size_t(12345),size_t(12346)}){
  reset({observed});recovery_required=12345;const auto result=ota_check(0);join_worker();
  if(observed==12344){CHECK(!result.ok&&std::string_view(result.reason)==kOtaNoMemory&&init_calls==0&&connects==0&&destroys==0);}
  else{CHECK(result.ok&&result.update_available&&init_calls==2&&connects==2&&destroys==2);}
  CHECK(begins==0&&selectors==0);
 }
 reset({12345,12344});recovery_required=12345;auto result=ota_check(0);join_worker();
 CHECK(!result.ok&&std::string_view(result.reason)==kOtaNoMemory&&init_calls==1&&connects==0&&destroys==1);
 for(size_t observed:{size_t(12344),size_t(12345),size_t(12346)}){
  reset_for_image({65536,65536,65536,65536,observed,observed});recovery_required=12345;
  raw_end_error=ESP_ERR_OTA_VALIDATE_FAILED; // No committed/restart terminal in this returning fixture.
  CHECK(start_confirmed()==tk::OtaStartResult::Started);run_selected();join_worker();
  if(observed==12344){CHECK(init_calls==2&&connects==2&&begins==0&&ends==0&&std::string_view(ota_get_status().message.data())==kOtaNoMemory);}
  else{CHECK(init_calls==3&&connects==3&&begins==1&&ends==1);}
  CHECK(selectors==0&&!ota_is_busy());
 }
 reset({SIZE_MAX});recovery_required=0;result=ota_check(0);join_worker();
 CHECK(!result.ok&&std::string_view(result.reason)==kOtaNoMemory&&init_calls==0&&connects==0);
 reset(); // Preserve record-capacity/default regression cases as their own matrix.
}
void entry_recovery_checks(){
 for(int shape:{0,1,2}){
  if(shape==2){
   reset_for_image({65536},400);entry_required=12345;entry_largest=12344;
   CHECK(start_confirmed(400)==tk::OtaStartResult::NoMemory);
   CHECK(entry_heap_reads==1&&begins==0&&selectors==0&&!ota_is_busy());
   CHECK(!ota_get_status().update_available);
   continue;
  }
  reset();entry_required=12345;entry_largest=12344;
  OtaStatusPod stale{};stale.update_available=true;stale.target_pr=7;
  copy_status_text(stale.available,"1.9.9");publish_check_status(stale);
  s_target_pr.store(7,std::memory_order_release);
  if(shape==0){const auto r=ota_check(400);CHECK(!r.ok&&!r.update_available&&std::string_view(r.reason)==kOtaNoMemory&&r.target_pr==400);}
  else CHECK((shape==1?ota_check_start(400):ota_start(400))==tk::OtaStartResult::NoMemory);
  const auto status=ota_get_status();
  CHECK(status.state==OtaState::Error&&std::string_view(status.message.data())==kOtaNoMemory&&!status.update_available);
  CHECK(status.target_pr==400&&(status.available[0] == 0));
  CHECK(entry_heap_reads==1&&largest_cursor==0&&!selected_task&&!s_operation.load());
  CHECK(init_calls==0&&connects==0&&begins==0&&selectors==0&&!ota_is_busy());
  CHECK(s_operation_gate.state()==tk::OtaIdentityGateState::Idle);
 }
 for(size_t observed:{size_t(12345),size_t(12346)}){
  reset();entry_required=12345;entry_largest=observed;
  const auto r=ota_check(0);join_worker();CHECK(r.ok&&r.update_available&&entry_heap_reads==1&&connects==2);
 }
 reset();entry_required=0;entry_largest=SIZE_MAX;
 CHECK(ota_check_start(0)==tk::OtaStartResult::NoMemory&&init_calls==0&&!selected_task);
 // Clean check reclaims s_operation immediately; retained reference checks use an un-reclaimed operation.
 reset();const auto clean_r=ota_check(0);join_worker();CHECK(clean_r.ok&&!s_operation.load());
 reset();hold_connect=true;const auto r=ota_check(0);
 {std::unique_lock<std::mutex> lock(connection_mutex);CHECK(connect_entered);}
 {std::lock_guard<std::mutex> lock(connection_mutex);release_connect=true;}connection_ready.notify_all();join_worker();
 CHECK(!r.ok);
 CHECK(s_operation_gate.try_begin(tk::OtaIdentityGateState::Ota));
 auto* old=s_operation.load(std::memory_order_acquire);CHECK(old);
 const auto phase=old->job.control.load();
 CHECK(ordinary_recovery_reference_ready_owned(tk::OtaIdentityGateState::Ota));
 CHECK(!ordinary_recovery_reference_ready_owned(tk::OtaIdentityGateState::HealthCommit));
 old->coordinator_done.store(false,std::memory_order_release);
 CHECK(!ordinary_recovery_reference_ready_owned(tk::OtaIdentityGateState::Ota));
 old->coordinator_done.store(true,std::memory_order_release);
 CHECK(ordinary_recovery_reference_ready_owned(tk::OtaIdentityGateState::Ota));
 CHECK(old==s_operation.load()&&phase==old->job.control.load()&&s_network_slot.owns(old->job));
 finish_operation(tk::OtaIdentityGateState::Ota);reset();
}
void parser_checks(){
 reset();manifest.assign(8193,'x');auto r=ota_check(0);join_worker();
 CHECK(!r.ok&&!r.update_available&&begins==0&&selectors==0);
 reset();extra_header="X-Bounded: "+std::string(1100,'a')+"\r\n";
 r=ota_check(0);join_worker();CHECK(!r.ok&&!r.update_available&&begins==0);
 reset();manifest="{\"version\":\"1.6.3\",\"version\":\"1.6.4\"}";
 r=ota_check(0);join_worker();CHECK(!r.ok&&!r.update_available&&begins==0);
}
void admission_checks(){
 reset();if(auto* mutex=s_lock.exchange(nullptr))vSemaphoreDelete(mutex);lock_ok=false;
 CHECK(ota_check_start(0)==tk::OtaStartResult::Unavailable&&!selected_task&&init_calls==0);
 lock_ok=true;
 for(bool image:{false,true}){
  auto start=[image](unsigned pr){return image?ota_start(pr,confirmed_offer):ota_check_start(pr);};
  for(auto owner:{tk::OtaIdentityGateState::Ota,tk::OtaIdentityGateState::IdentityMutation,
                 tk::OtaIdentityGateState::FaultRestart,tk::OtaIdentityGateState::HealthCommit,
                 tk::OtaIdentityGateState::ConfigRestart}){
   reset();CHECK(s_operation_gate.try_begin(owner));CHECK(start(400)==tk::OtaStartResult::Busy);
   CHECK(!selected_task&&init_calls==0&&s_operation_gate.state()==owner);CHECK(s_operation_gate.finish(owner));
  }
  if(image)reset_for_image();else reset();create_ok=false;CHECK(start(0)==tk::OtaStartResult::InternalError);
  CHECK(!ota_is_busy()&&init_calls==0);
 }
 for(auto raw:{ESP_OTA_IMG_NEW,ESP_OTA_IMG_PENDING_VERIFY}){
  reset();sdk_state=raw;CHECK(ota_start(0)==tk::OtaStartResult::PendingVerification&&queries==1&&!selected_task);
  CHECK(ota_check_start(0)==tk::OtaStartResult::Started&&queries==1);run_selected();join_worker();
 }
 for(auto raw:{ESP_OTA_IMG_INVALID,ESP_OTA_IMG_ABORTED,static_cast<esp_ota_img_states_t>(17)}){
  reset();sdk_state=raw;CHECK(ota_start(0)==tk::OtaStartResult::Unavailable&&queries==1&&!selected_task);
 }
 reset();CHECK(ota_refresh_verification_cache()==tk::OtaVerificationState::Stable);
 sdk_state=ESP_OTA_IMG_PENDING_VERIFY;CHECK(ota_start(0)==tk::OtaStartResult::PendingVerification&&queries==2);
 reset();CHECK(ota_check_start(0)==tk::OtaStartResult::Started&&selected_stack==8192&&selected_priority==tk::kPrioOtaCheck);
 run_selected();join_worker();CHECK(!ota_is_busy()&&ota_get_status().update_available);
}
void quarantine_checks(){
 reset();hold_connect=true;
 const auto r=ota_check(0);
 {std::unique_lock<std::mutex> lock(connection_mutex);CHECK(connect_entered);}
 CHECK(!r.ok&&std::string_view(r.reason)=="update check deadline reached"&&!ota_is_busy()&&begins==0);
 CHECK(s_operation.load()&&s_operation.load()->job.retired()&&!s_operation.load()->coordinator.can_reclaim());
 CHECK(s_operation_gate.try_begin(tk::OtaIdentityGateState::Ota));
 CHECK(!ordinary_recovery_reference_ready_owned(tk::OtaIdentityGateState::Ota));
 finish_operation(tk::OtaIdentityGateState::Ota);
 const auto old_status=ota_get_status();
 CHECK(ota_check_start(0)==tk::OtaStartResult::Busy&&connects==1);
 {std::lock_guard<std::mutex> lock(connection_mutex);release_connect=true;}connection_ready.notify_all();join_worker();
 CHECK(s_operation.load()->job.phase()==tk::ota::Phase::Acked&&begins==0&&selectors==0&&destroys==1);
 CHECK(ota_get_status().message==old_status.message&&ota_get_status().update_available==old_status.update_available);
 CHECK(ota_check_start(0)==tk::OtaStartResult::Started);run_selected();join_worker();CHECK(!ota_is_busy());
}
void raw_memory_checks(){
 // Real RawWriter invokes each passive SDK effect once; write failure must abort a live
 // handle, whereas esp_ota_end consumes that handle even when it returns NO_MEM.
 for(int call:{1,2}){
  reset_for_image();raw_write_error_at=call;raw_write_error=ESP_ERR_NO_MEM;
  CHECK(start_confirmed()==tk::OtaStartResult::Started);run_selected();join_worker();
  CHECK(std::string_view(ota_get_status().message.data())==kOtaNoMemory&&!ota_get_status().update_available);
  CHECK(begins==1&&writes==call&&aborts==1&&ends==0&&selectors==0&&restart_calls==0);
  CHECK(!raw_handle_live&&!ota_is_busy());
 }
 reset_for_image();raw_end_error=ESP_ERR_NO_MEM;
 CHECK(start_confirmed()==tk::OtaStartResult::Started);run_selected();join_worker();
 CHECK(std::string_view(ota_get_status().message.data())==kOtaNoMemory&&!ota_get_status().update_available);
 CHECK(begins==1&&writes>0&&ends==1&&aborts==0&&selectors==0&&restart_calls==0);
 CHECK(!raw_handle_live&&!ota_is_busy());
}
void checkpoint_semantics_checks(){
 reset();
 tk::ota::memory_checkpoint("sample_probe",17,23,12345);
 auto rows=records();
 CHECK(rows.size()==1&&rows[0].generation==17&&rows[0].origin==23);
 CHECK(rows[0].free==diagnostic_free&&rows[0].largest==12345&&largest_cursor==0);
 tk::ota::memory_checkpoint("ordinary_probe",19,29);
 rows=records();CHECK(rows.size()==2&&rows[1].largest==diagnostic_largest&&largest_cursor==0);
 reset({65536,18444});auto result=ota_check(0);join_worker();rows=records();
 CHECK(!result.ok&&std::string_view(result.reason)==kOtaNoMemory&&init_calls==1&&connects==0&&destroys==1);
 CHECK(largest_cursor==2&&phase_count(rows,"tls_pre_init")==1&&phase_count(rows,"tls_post_context")==1);
 for(const auto& row:rows){
  if(std::strcmp(row.phase,"tls_pre_init")==0)CHECK(row.largest==65536);
  if(std::strcmp(row.phase,"tls_post_context")==0)CHECK(row.largest==18444);
 }
 CHECK(phase_count(rows,"tls_connected")==0&&phase_count(rows,"tls_destroyed")==1);
 for(size_t limit:{size_t(71),size_t(1)}){
  reset();read_limit=limit;const auto expected_gen=s_offer_serial.load()+1;
  result=ota_check(0);join_worker();rows=records();
  CHECK(!s_operation.load()&&phase_count(rows,"reclaim_ready")==1);
  CHECK(result.ok&&result.update_available&&init_calls==2&&connects==2&&destroys==2);
  CHECK(largest_cursor==4&&begins==0&&selectors==0);
  for(const char* phase:{"before_operation","operation_ready","tasks_ready","manifest_ready","notes_ready","reclaim_ready"})
   CHECK(phase_count(rows,phase)==1);
  for(const char* phase:{"tls_pre_init","tls_post_context","tls_connected","headers_observed","tls_destroyed","metadata_closed"})
   CHECK(phase_count(rows,phase)==2);
  const std::array<const char*,6> sequence{{"tls_pre_init","tls_post_context","tls_connected",
    "headers_observed","tls_destroyed","metadata_closed"}};
  size_t next=0;
  for(const auto& row:rows){
   const unsigned want_gen=(std::strcmp(row.phase,"before_operation")==0)?expected_gen:1u;
   CHECK(row.generation==want_gen&&row.origin==0&&row.free==diagnostic_free);
   if(std::find_if(sequence.begin(),sequence.end(),[&](const char* phase){return std::strcmp(row.phase,phase)==0;})!=sequence.end()){
    CHECK(std::strcmp(row.phase,sequence[next%sequence.size()])==0);++next;
   }
   if(std::strcmp(row.phase,"headers_observed")==0){
    CHECK(row.header_end>1&&row.delivered>=row.header_end);
    if(limit==1)CHECK(row.delivered==row.header_end);
   }
  }
  CHECK(next==12);
  clean_previous();
 }
 for(bool fail_sample:{false,true}){
  reset();throw_memory_sample=fail_sample;throw_memory_log=!fail_sample;
  result=ota_check(0);join_worker();
  CHECK(result.ok&&result.update_available&&init_calls==2&&connects==2&&destroys==2);
  CHECK(largest_cursor==4&&begins==0&&selectors==0&&info_calls>0&&records().empty());
  throw_memory_sample=throw_memory_log=false;
 }
 reset();
}
void budget_checks(){
 reset_for_image();jump_image_clock=reject_late_effect=true;
 CHECK(start_confirmed()==tk::OtaStartResult::Started);
 CHECK(s_operation.load()&&s_operation.load()->job.deadline_ms>30000);
 run_selected();join_worker();
 // Prompt reclaim freed s_operation after Deadline; tight deadline is proven by abort before end.
 CHECK(!s_operation.load()&&image_clock_jumped);
 CHECK(ota_get_status().state==OtaState::Error);
 CHECK(std::string_view(ota_get_status().message.data())=="update deadline reached");
 CHECK(begins==1&&writes>0&&aborts==1&&ends==0&&selectors==0&&restart_calls==0);
 CHECK(!raw_handle_live&&!ota_is_busy()&&!ota_get_status().update_available);
}
void cleanup_cas_checks(){
 reset();cleanup_hook_armed=true;const auto result=ota_check(0);
 CHECK(!result.ok&&std::string_view(result.reason)=="update check deadline reached"&&cleanup_hook_entered);
 CHECK(worker_returned||worker_paused_after_cleanup);
 // Prompt reclaim succeeds only if kRetired was preserved and worker reached Phase::Acked.
 CHECK(!s_operation.load()&&phase_count(records(),"reclaim_ready")==1);
 join_worker();CHECK(connects==1&&destroys==1);
 CHECK(!ota_is_busy()&&begins==0&&selectors==0);
 CHECK(ota_check_start(0)==tk::OtaStartResult::Started);run_selected();join_worker();CHECK(!ota_is_busy());
}
[[noreturn]] void cleanup_failed_checks(){
 reset();const auto first=ota_check(0);join_worker();CHECK(first.ok&&first.update_available);
 reset();changelog_destroy_fails=true;const auto result=ota_check(0);join_worker();
 CHECK(!result.ok&&!result.update_available);
 CHECK(ota_get_status().state==OtaState::Error&&!ota_get_status().update_available);
 auto* operation=s_operation.load();CHECK(operation);
 CHECK(operation->job.retired()&&operation->job.phase()==tk::ota::Phase::CleanupFailed);
 CHECK(operation->coordinator.writer_lease_released()&&operation->coordinator_done.load());
 CHECK(!operation->coordinator.can_reclaim()&&!ota_is_busy());
 CHECK(connects==2&&destroys==2&&begins==0&&writes==0&&ends==0&&selectors==0&&aborts==0);
 CHECK(ota_check_start(0)==tk::OtaStartResult::Busy&&connects==2);
 // A failed SDK destroy has no truthful Ack/reclaim path. Exit only this disposable
 // quarantine fixture; this is deliberately NOT an LSan/task-reclamation assertion.
 std::cout<<"OTA failed cleanup withdraws offer and retains slot; checks "<<checks<<'\n'<<std::flush;
 std::_Exit(0);
}
void bootloader_compatibility_checks(){
 using namespace tk::ota;
 const auto stable_idf=tk::ota_idf_version("v6.1");
 CHECK(stable_idf&&stable_idf==tk::ota_idf_version("v6.1.0"));
 CHECK(tk::ota_idf_version("v6.1.10")>tk::ota_idf_version("v6.1.2"));
 for(const char* bad:{"","6.1","v6","v6.1.","v6.1.0.0","v6.65536","v6.1-dev"})
  CHECK(!tk::ota_idf_version(bad));

 std::array<uint8_t,5> region{1,2,3,0xff,0xff};
 BootloaderReference reference{3,*stable_idf,{}};
 CHECK(sha256(region.data(),reference.bytes,reference.sha256)==PSA_SUCCESS);
 CHECK(reference.matches(region.data(),region.size())&&reference.matches(region.data(),3));
 CHECK(!reference.matches(region.data(),2));
 region[4]=0;CHECK(!reference.matches(region.data(),region.size()));
 region[4]=0xff;region[1]=0;CHECK(!reference.matches(region.data(),region.size()));

 constexpr char stable_hash[]="9a748963c3df8925b1450ce0db72b79adb7d4645550639bab0ba97d86bcc4998";
 Digest reviewed{};CHECK(tk::parse_ota_sha256(stable_hash,reviewed));
 CHECK(offered_bootloader_idf(24832,reviewed)&&*offered_bootloader_idf(24832,reviewed)==*stable_idf);
 CHECK(!offered_bootloader_idf(24831,reviewed));
 for(bool installed_via_usb:{true,false}){
  reset();
  retained_idf=installed_via_usb?"v6.1.1":"v6.1";
  std::snprintf(running_description.version,sizeof(running_description.version),"1.6.4-dev.1");
  std::snprintf(running_description.idf_ver,sizeof(running_description.idf_ver),"v6.1.1");
  candidate_idf="v6.1";
  manifest=selected_manifest();
  const auto pos=manifest.find("{\"path\":");CHECK(pos!=manifest.npos);
  manifest.insert(pos,std::string("{\"path\":\"bootloader-esp32.bin\",\"size\":24832,\"sha256\":\"")+stable_hash+"\"},");
  const auto result=ota_check(0);join_worker();
  CHECK(result.update_available==!installed_via_usb&&result.ok==!installed_via_usb);
  if(installed_via_usb){
   CHECK(std::string_view(result.reason).find("predates installed bootloader")!=std::string_view::npos);
   CHECK(connects==1&&!ota_get_status().offer_id[0]);
  }else{
   confirmed_offer=ota_get_status().offer_id.data();CHECK(!confirmed_offer.empty());
   raw_end_error=ESP_ERR_OTA_VALIDATE_FAILED; // Stop after the compatible image was written.
   CHECK(start_confirmed()==tk::OtaStartResult::Started);run_selected();join_worker();
   CHECK(begins==1&&writes>0&&ends==1&&selectors==0);
  }
 }
 // Old/custom manifests have no reviewed bootloader. Both feeds and raw uploads must
 // independently reject incompatible app descriptor bytes before opening the inactive slot.
 for(bool direct:{false,true}){
  for(unsigned failure:{0u,1u,2u,3u}){
   reset_for_image();
   retained_idf="v6.1.2";
   if(failure==1)candidate_idf="unrecognized";
   if(failure==2){boot_desc_result=ESP_ERR_NOT_FOUND;boot_region.fill(0xff);}
   if(failure==3)boot_desc_result=ESP_FAIL;
   if(direct){
    ota_set_channel(tk::OtaChannel::Dev);upload_body=image_body();
    httpd_req_t request{&http_server_marker,upload_body.size()};bool handed=false;
    CHECK(ota_upload_start(&request,handed)==tk::OtaStartResult::Started&&handed);
    run_selected();CHECK(async_completions==1);
   }else{
    CHECK(start_confirmed()==tk::OtaStartResult::Started);run_selected();join_worker();
   }
   CHECK(begins==0&&writes==0&&ends==0&&selectors==0&&!ota_is_busy()&&!boot_mapped);
   const std::string message=ota_get_status().message.data();
   CHECK(message.find(failure==0?"predates installed bootloader":failure==1?
                      "unrecognized app ESP-IDF":"installed bootloader ESP-IDF unknown")!=message.npos);
  }
 }
}
void image_checks(){
 for(const char* bad:{"1.6.4","1.6.2","01.6.3"}){
  reset_for_image();image_version=bad;CHECK(start_confirmed()==tk::OtaStartResult::Started);run_selected();join_worker();
  CHECK(begins==0&&writes==0&&ends==0&&selectors==0&&!ota_is_busy());
 }
 reset_for_image();inactive.address=0x9000;CHECK(start_confirmed()==tk::OtaStartResult::Started);run_selected();join_worker();
 CHECK(begins==0&&writes==0&&ends==0&&selectors==0&&!ota_is_busy());
 reset_for_image();hold_image_read=true;
 CHECK(start_confirmed()==tk::OtaStartResult::Started);run_selected();
 {std::unique_lock<std::mutex> lock(connection_mutex);CHECK(image_read_entered);}
 CHECK(begins==1&&writes>0&&aborts==1&&ends==0&&selectors==0&&!ota_is_busy());
 CHECK(s_operation.load()->job.retired()&&!s_operation.load()->coordinator.can_reclaim());
 CHECK(ota_start(0)==tk::OtaStartResult::Busy);const int prior_writes=writes.load();
 {std::lock_guard<std::mutex> lock(connection_mutex);release_connect=true;}connection_ready.notify_all();join_worker();
 CHECK(writes==prior_writes&&aborts==1&&ends==0&&selectors==0);
 reset_for_image();raw_end_error=ESP_ERR_OTA_VALIDATE_FAILED;
 CHECK(start_confirmed()==tk::OtaStartResult::Started);run_selected();join_worker();
 CHECK(begins==1&&writes>0&&ends==1&&selectors==0&&!ota_is_busy());
 reset_for_image({65536,65536,65536,65536,18444});
 CHECK(start_confirmed()==tk::OtaStartResult::Started);run_selected();join_worker();
 CHECK(std::string_view(ota_get_status().message.data())==kOtaNoMemory&&begins==0&&selectors==0&&!ota_is_busy());
}
// A real atomic backing with a false trait executes the actual non-lock-free branch on host.
// The competing phase writer is an unconditional effect; it does not mirror transport decisions.
struct CasBackedControl {
 static constexpr bool is_always_lock_free=false;
 std::atomic<std::uint32_t> value{0};
 std::uint32_t load(std::memory_order order)const noexcept{return value.load(order);}
 bool compare_exchange_strong(std::uint32_t& expected,std::uint32_t desired,
     std::memory_order success,std::memory_order failure)noexcept{
  return value.compare_exchange_strong(expected,desired,success,failure);
 }
};
void control_rmw_concurrency_checks(){
 for(unsigned round=0;round<32;++round){
  CasBackedControl control;std::atomic<bool> start{false};
  auto wait=[&]{while(!start.load(std::memory_order_acquire))std::this_thread::yield();};
  std::thread retire([&]{wait();tk::ota::publish_control_bits(control,tk::ota::kRetired);});
  std::thread close([&]{wait();tk::ota::publish_control_bits(control,tk::ota::kClose);});
  std::thread phase([&]{wait();auto previous=control.value.load(std::memory_order_acquire);
   while(!control.value.compare_exchange_strong(previous,
     (previous&~tk::ota::kPhaseMask)|static_cast<std::uint32_t>(tk::ota::Phase::Reading),
     std::memory_order_acq_rel,std::memory_order_acquire)){}
  });
  start.store(true,std::memory_order_release);retire.join();close.join();phase.join();
  CHECK(control.value.load(std::memory_order_acquire)==
    (tk::ota::kRetired|tk::ota::kClose|static_cast<std::uint32_t>(tk::ota::Phase::Reading)));
 }
}
void prompt_reclaim_and_growth_checks(){
 static_assert(sizeof(OtaOperation)>=3072&&sizeof(OtaOperation)<4600);
 // Pre-init lock at boot creates s_lock before any /ota/* call.
 reset();if(auto* mutex=s_lock.exchange(nullptr))vSemaphoreDelete(mutex);
 ota_init_lock();CHECK(s_lock.load()!=nullptr);

 // Manifest larger than the initial 4096 B reserve grows boundedly up to 8192 B and reclaims promptly.
 reset();
 manifest=selected_manifest();manifest.pop_back();manifest+=",\"notes\":\""+std::string(4500,'n')+"\"}";
 const auto gen1=s_offer_serial.load()+1;
 auto r=ota_check(0);join_worker();
 CHECK(r.ok&&r.update_available&&!s_operation.load());
 {
  const auto rows=records();
  CHECK(phase_count(rows,"reclaim_ready")==1);
  for(const auto& row:rows){
   if(std::strcmp(row.phase,"before_operation")==0)CHECK(row.generation==gen1);
  }
 }

 // Second consecutive check increments before_operation generation and reclaims on start_network_task failure too.
 reset();create_ok=false;
 const auto gen2=s_offer_serial.load()+1;
 CHECK(gen2==gen1+1);
 CHECK(ota_check_start(0)==tk::OtaStartResult::InternalError);
 CHECK(!s_operation.load()&&!ota_is_busy());
 {
  const auto rows=records();
  CHECK(phase_count(rows,"reclaim_ready")==1);
  for(const auto& row:rows){
   if(std::strcmp(row.phase,"before_operation")==0)CHECK(row.generation==gen2);
  }
 }

 // Default kOtaRecoveryEntryRequiredB (55296 B) rejects 55295 B and admits 55296 B and 57344 B.
 reset();entry_largest=55295;
 CHECK(ota_check_start(0)==tk::OtaStartResult::NoMemory&&init_calls==0&&!s_operation.load());
 for(const size_t ok_largest:{size_t(55296),size_t(57344)}){
  reset();entry_largest=ok_largest;
  const auto ok_r=ota_check(0);join_worker();
  CHECK(ok_r.ok&&ok_r.update_available&&!s_operation.load());
 }

 // MQTTS TLS pause/resume around OTA admission, refusal, busy fallback, and completion.
 // Pausing an active MQTTS TLS bridge BEFORE entry sampling frees contiguous INTERNAL heap
 // (48128 B -> 106496 B) so both /ota/check and immediate /ota/update admit cleanly and
 // resume MQTTS on non-reboot exit.
 reset();
 entry_largest=48128;
 mqtt_ota_pause_mode=tk::MqttOtaPauseResult::Paused;
 mqtt_ota_pause_frees_to=106496;
 {
  const auto ok_r=ota_check(0);join_worker();
  CHECK(ok_r.ok&&ok_r.update_available&&!ota_is_busy());
  CHECK(mqtt_ota_pause_calls==1&&mqtt_ota_resume_calls==1&&!mqtt_ota_paused.load());
  CHECK(warn_calls==0);
 }
 // Immediate POST /ota/update with fragmented 48128 B pre-pause heap also pauses before
 // admission, passes OperationEntry, and resumes MQTTS on non-reboot failure.
 {
  const auto status=ota_get_status();CHECK(status.offer_id[0]);confirmed_offer=status.offer_id.data();
  entry_largest=48128;mqtt_ota_pause_frees_to=106496;raw_end_error=ESP_ERR_OTA_VALIDATE_FAILED;
  CHECK(start_confirmed()==tk::OtaStartResult::Started);
  CHECK(mqtt_ota_pause_calls==2&&mqtt_ota_paused.load());
  run_selected();join_worker();
  CHECK(!ota_is_busy()&&mqtt_ota_resume_calls==2&&!mqtt_ota_paused.load());
 }
 // Entry NoMemory refusal logs a warning AND resumes MQTTS before returning Idle.
 reset();
 entry_largest=48128;
 mqtt_ota_pause_mode=tk::MqttOtaPauseResult::Paused;
 mqtt_ota_pause_frees_to=0;
 CHECK(ota_check_start(0)==tk::OtaStartResult::NoMemory&&!ota_is_busy());
 CHECK(mqtt_ota_pause_calls==1&&mqtt_ota_resume_calls==1&&!mqtt_ota_paused.load());
 CHECK(warn_calls==1&&s_operation_gate.state()==tk::OtaIdentityGateState::Idle);
 // Busy MQTTS pause warns, does not claim/resume another owner's pause, and falls through
 // to the fail-closed OperationEntry heap check.
 reset();
 entry_largest=48128;
 mqtt_ota_pause_mode=tk::MqttOtaPauseResult::Busy;
 CHECK(ota_check_start(0)==tk::OtaStartResult::NoMemory&&!ota_is_busy());
 CHECK(mqtt_ota_pause_calls==1&&mqtt_ota_resume_calls==0&&warn_calls==2);
 reset();
 entry_largest=65536;
 mqtt_ota_pause_mode=tk::MqttOtaPauseResult::Busy;
 {
  const auto ok_r=ota_check(0);join_worker();
  CHECK(ok_r.ok&&ok_r.update_available&&mqtt_ota_pause_calls==1&&mqtt_ota_resume_calls==0&&warn_calls==1);
 }
 // OtaOperation allocation failure after MQTTS pause still resumes MQTTS cleanly.
 reset();
 mqtt_ota_pause_mode=tk::MqttOtaPauseResult::Paused;
 fail_nothrow_alloc=true;
 CHECK(ota_check_start(0)==tk::OtaStartResult::NoMemory&&!ota_is_busy());
 CHECK(mqtt_ota_pause_calls==1&&mqtt_ota_resume_calls==1&&!mqtt_ota_paused.load());

 // In-place redirect resolution supports relative, scheme-relative, and absolute HTTPS targets.
 reset();
 redirect_locations={"/v2/../v2/sub/manifest.json","//cdn.example/ota/m.json?v=1"};
 r=ota_check(0);join_worker();
 CHECK(r.ok&&r.update_available&&!s_operation.load()&&connects==4);
 CHECK(requested_requests.size()==4);
 CHECK(requested_requests[1].find("GET /v2/sub/manifest.json HTTP/1.1\r\nHost: update.example\r\n")!=std::string::npos);
 CHECK(requested_requests[2].find("GET /ota/m.json?v=1 HTTP/1.1\r\nHost: cdn.example\r\n")!=std::string::npos);

 // Mid-transfer MetadataSink::append OOM (>4096 B manifest growth) fails closed cleanly and reclaims.
 reset();
 manifest=selected_manifest();manifest.pop_back();manifest+=",\"notes\":\""+std::string(4500,'n')+"\"}";
 fail_body_alloc_countdown=2;
 r=ota_check(0);join_worker();
 CHECK(!r.ok&&!r.update_available&&std::string_view(r.reason)==kOtaNoMemory&&init_calls==1&&connects==1&&destroys==1&&!s_operation.load()&&fail_body_alloc_countdown==0);

 // Optional-changelog mid-transfer MetadataSink::append OOM (>1536 B growth) withdraws the manifest offer as NoMemory.
 reset();
 changelog="{\"version\":\"1.6.3\",\"changelog\":\""+std::string(2600,'c')+"\"}";
 fail_body_alloc_countdown=3;
 r=ota_check(0);join_worker();
 CHECK(!r.ok&&!r.update_available&&std::string_view(r.reason)==kOtaNoMemory&&init_calls==2&&connects==2&&destroys==2&&!s_operation.load()&&fail_body_alloc_countdown==0);

 // Direct resolve_redirect boundary, scheme-smuggling, query, dot-segment, and authority/fragment rejection checks.
 {
  auto set_buf=[](const char* s){
   std::array<char,tk::ota::kUrlBytes> b{};
   std::snprintf(b.data(),b.size(),"%s",s);
   return b;
  };
  constexpr const char* kBase="https://update.example/v1/m.json";
  { auto b=set_buf(""); CHECK(!tk::ota::resolve_redirect(kBase,b)); }
  { std::array<char,tk::ota::kUrlBytes> b; b.fill('a'); CHECK(!tk::ota::resolve_redirect(kBase,b)); }
  { auto b=set_buf("/m.json"); CHECK(!tk::ota::resolve_redirect("http://update.example/m.json",b)); }
  {
   std::string rel="//cdn.example/";rel.append(tk::ota::kUrlBytes-6-rel.size(),'a');
   CHECK(rel.size()==tk::ota::kUrlBytes-6);
   auto b=set_buf(rel.c_str());
   CHECK(!tk::ota::resolve_redirect(kBase,b));
  }
  {
   std::string rel="//cdn.example/";rel.append(tk::ota::kUrlBytes-7-rel.size(),'a');
   CHECK(rel.size()==tk::ota::kUrlBytes-7);
   auto b=set_buf(rel.c_str());
   CHECK(tk::ota::resolve_redirect(kBase,b));
   CHECK(std::string_view(b.data()).size()==1023);
  }
  {
   std::string base_dir="https://update.example/very/long/";
   std::string rel(tk::ota::kUrlBytes-base_dir.size(),'x');
   auto b=set_buf(rel.c_str());
   CHECK(!tk::ota::resolve_redirect(base_dir.c_str(),b));
  }
  for(const char* bad:{"javascript:alert(1)","http:evil.example/x","foo:bar/baz","https://user@update.example/m.json","/m.json#frag"}){
   auto b=set_buf(bad);
   CHECK(!tk::ota::resolve_redirect(kBase,b));
  }
  { auto b=set_buf("/a:b/m.json"); CHECK(tk::ota::resolve_redirect(kBase,b)&&std::string_view(b.data())=="https://update.example/a:b/m.json"); }
  { auto b=set_buf("sub/a:b"); CHECK(tk::ota::resolve_redirect("https://update.example/v2/manifest.json",b)&&std::string_view(b.data())=="https://update.example/v2/sub/a:b"); }
  { auto b=set_buf("?v=2"); CHECK(tk::ota::resolve_redirect("https://update.example/ota/m.json?v=1",b)&&std::string_view(b.data())=="https://update.example/ota/m.json?v=2"); }
  { auto b=set_buf("?v=2"); CHECK(tk::ota::resolve_redirect("https://update.example",b)&&std::string_view(b.data())=="https://update.example/?v=2"); }
  { auto b=set_buf("/../../../etc/passwd"); CHECK(tk::ota::resolve_redirect("https://update.example/a/b/c",b)&&std::string_view(b.data())=="https://update.example/etc/passwd"); }
  { auto b=set_buf("/a/b/.."); CHECK(tk::ota::resolve_redirect("https://update.example/v1/m.json",b)&&std::string_view(b.data())=="https://update.example/a/"); }
  { auto b=set_buf("/a/."); CHECK(tk::ota::resolve_redirect("https://update.example/v1/m.json",b)&&std::string_view(b.data())=="https://update.example/a/"); }
  { auto b=set_buf("../x"); CHECK(tk::ota::resolve_redirect("https://update.example/a/b/c",b)&&std::string_view(b.data())=="https://update.example/a/x"); }
 }
 reset();
}
}
#include "ota_offer_http_fixture.hpp"
int main(int argc,char** argv){
 using namespace fixture;
 static_assert(!std::is_copy_constructible_v<tk::ota::RawWriter> &&
               !std::is_move_constructible_v<tk::ota::RawWriter>);
 terminal_case=argc==2?argv[1]:"normal";
 if(terminal_case=="commit"){
  reset_for_image();mqtt_ota_pause_mode=tk::MqttOtaPauseResult::Paused;
  CHECK(start_confirmed()==tk::OtaStartResult::Started);run_selected();CHECK(false);
 }
 if(terminal_case=="upload-commit"||terminal_case=="upload-uncertain"){
  reset();ota_set_channel(tk::OtaChannel::Dev);upload_body=image_body();
  // Repeating the same app version is intentional for local build iterations.
  std::snprintf(running_description.version,sizeof(running_description.version),"1.6.3");
  if(terminal_case=="upload-uncertain")raw_select_error=ESP_FAIL;
  httpd_req_t request{&http_server_marker,upload_body.size()};bool handed=false;
  CHECK(ota_upload_start(&request,handed)==tk::OtaStartResult::Started&&handed);
  run_selected();CHECK(false);
 }
 if(terminal_case=="uncertain"){
  reset_for_image();raw_select_error=ESP_FAIL;CHECK(start_confirmed()==tk::OtaStartResult::Started);run_selected();CHECK(false);
 }
 if(terminal_case=="cleanup-failed")cleanup_failed_checks();
 if(terminal_case=="deferred-inline"){
  reset();queue_inline=true;http_request_live=true;
  (void)ota_check_start_after_http(0,&http_server_marker);
  CHECK(false); // Must first fail the actual entry sample's live-request assertion.
 }
 if(terminal_case=="deferred-task-uncertain"){
  reset();CHECK(ota_check_start_after_http(0,&http_server_marker)==tk::OtaStartResult::Started);
  throw_create=true;run_queued_http();
  CHECK(ota_is_busy()&&s_operation.load()&&!s_operation.load()->coordinator_done.load());
  CHECK(s_deferred_check.ticket==0&&ota_get_status().state==OtaState::Error);
  CHECK(init_calls==0&&ota_check_start(0)==tk::OtaStartResult::Busy);
  std::cout<<"OTA uncertain deferred coordinator retained owner; checks "<<checks<<'\n'<<std::flush;
  std::_Exit(0); // A possibly created coordinator still owns its Operation.
 }
 if(terminal_case=="budget")budget_checks();
 else if(terminal_case=="offer-exhaustion"||terminal_case=="channel-exhaustion")
  exhaustion_checks(terminal_case=="channel-exhaustion");
 else if(terminal_case=="image-binding")image_binding_checks();
 else if(terminal_case=="cleanup-cas")cleanup_cas_checks();
 else {
  CHECK(terminal_case=="normal");
  deferred_http_checks();dev_source_error_checks();memory_checks();manifest_lifetime_checks();recovery_policy_checks();entry_recovery_checks();parser_checks();admission_checks();quarantine_checks();bootloader_compatibility_checks();image_checks();raw_memory_checks();
  upload_checks();
  offer_binding_checks();dev_preview_binding_checks();hash_binding_checks();image_binding_checks();
  checkpoint_semantics_checks();
  control_rmw_concurrency_checks();
  prompt_reclaim_and_growth_checks();
 }
 clean_previous();
 // Release only the passive status mutex after every actual worker is joined and context gone.
 if(auto* mutex=s_lock.exchange(nullptr))vSemaphoreDelete(mutex);
 std::cout<<"OTA application checks "<<checks<<'\n';return 0;
}
