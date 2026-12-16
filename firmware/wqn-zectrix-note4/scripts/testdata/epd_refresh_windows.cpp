#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using esp_err_t = int;
constexpr int ESP_OK=0, ESP_FAIL=1, ESP_ERR_INVALID_ARG=2, ESP_ERR_INVALID_STATE=3, ESP_ERR_NOT_FINISHED=4;
#define ESP_RETURN_ON_ERROR(expr,...) do { const auto e=(expr); if(e!=ESP_OK)return e; } while(0)
#define ESP_RETURN_ON_FALSE(expr,e,...) do { if(!(expr))return e; } while(0)
template<class... T> void HostLog(T...) {}
#define ESP_LOGW(...) HostLog(__VA_ARGS__)
#define ESP_LOGI(...) HostLog(__VA_ARGS__)
constexpr char kTag[]="epd-window-host";
constexpr int kEpdWidth=400, kEpdHeight=300, kEpdBytesPerRow=50;
constexpr int kEpdFramebufferSize=kEpdBytesPerRow*kEpdHeight;
constexpr int kPartialCommandBusyTimeoutMs=1500, kPanelStatusProbeTimeoutMs=800;
std::array<uint8_t,kEpdFramebufferSize> current{}, previous{};
uint8_t* g_framebuffer=current.data();
uint8_t* g_previous_framebuffer=previous.data();
bool g_previous_framebuffer_synced=true;
bool g_epd_rail_powered=true, g_epd_powered=true, g_hot_refresh_ok=true;
@@RECT@@

// The controller port deliberately retains the last 0x83 window across 0x10.
// RAM addressing is modeled; optical waveforms and BUSY are not simulated.
struct Window { int x0=0,x1=399,y0=0,y1=299; } window;
std::array<uint8_t,kEpdWidth*kEpdHeight> ram{};
std::vector<uint8_t> commands, parameters;
uint8_t command=0;
size_t position=0, written_bytes=0;
int refreshes=0;
std::array<unsigned,4> transitions{};
bool fail_window_command=false;
int fail_window_data=-1;

int SendCommand(uint8_t value) {
    commands.push_back(value); command=value; parameters.clear();
    if(value==0x83 && fail_window_command)return ESP_FAIL;
    if(value==0x10)position=0;
    return ESP_OK;
}
int SendData(uint8_t value) {
    if(command==0x83 && static_cast<int>(parameters.size())==fail_window_data)return ESP_FAIL;
    parameters.push_back(value);
    if(command==0x83 && parameters.size()==9) {
        window={parameters[0]*256+parameters[1],parameters[2]*256+parameters[3],
                parameters[4]*256+parameters[5],parameters[6]*256+parameters[7]};
        assert(parameters[8]==1 && window.x0<=window.x1 && window.y0<=window.y1);
    }
    return ESP_OK;
}
int WriteBytes(const uint8_t* bytes,size_t size) {
    assert(command==0x10);
    const int width=window.x1-window.x0+1, height=window.y1-window.y0+1;
    for(size_t i=0;i<size;++i) for(int shift=6;shift>=0;shift-=2) {
        const size_t offset=position++ % (width*height);
        const int x=window.x0+offset%width, y=window.y0+offset/width;
        assert(x>=0 && x<kEpdWidth && y>=0 && y<kEpdHeight);
        const auto transition = (bytes[i] >> shift) & 3;
        ++transitions[transition];
        ram[y*kEpdWidth+x]=transition & 1;
    }
    written_bytes+=size; return ESP_OK;
}
int EnsurePanelReadyForWrite(bool hot) { if(!hot)window={}; return ESP_OK; }
int PreparePanelForFramebufferWrite() { return ESP_OK; }
int PreparePanelForLocalPartialWrite() { return ESP_OK; }
int WaitPanelStatusReady(int,int) { return ESP_OK; }
int WaitBusyTimeout(int) { return ESP_OK; }
void vTaskDelay(unsigned) {}
#define pdMS_TO_TICKS(value) (value)
void FeedTwdtIfSubscribed() {}
bool ShouldKeepEpdPowered() { return true; }
int TriggerDisplayUpdate(bool,bool) { ++refreshes; return ESP_OK; }
@@FIND_RECT@@
@@ALIGN_RECT@@
@@CLAMP_RECT@@

@@PACK@@
@@INTERLEAVE@@
@@SET_WINDOW@@
@@HOT_PRELUDE@@
@@WRITE_FRAME@@
@@WRITE_RECT@@

bool g_epd_booster_on = true, g_last_partial_was_full_frame = false;
bool g_rtc_last_frame_crc_valid = true;
uint32_t g_rtc_last_frame_crc = 0;
unsigned g_partial_refreshes_since_full = 0, g_heavy_partials_since_full = 0;
constexpr unsigned kMaxPartialRefreshesBeforeFull = 240, kMaxHeavyPartialsBeforeFull = 10;
constexpr int kEpdBusy = 8;
int busy_level = 1;
int gpio_get_level(int) { return busy_level; }
uint32_t esp_crc32_le(uint32_t, const uint8_t*, size_t) { return 123; }
void DropEpdHotState(bool rail, bool invalidate)
{
    if (rail) g_epd_rail_powered = false;
    if (invalidate) g_previous_framebuffer_synced = false;
}
@@INK_MOTION@@

int checks=0;
#define CHECK(expr) do {++checks;if(!(expr)){ \
    std::fprintf(stderr,"FAIL EPD window line %d: %s\n",__LINE__,#expr);std::exit(1);}}while(0)
bool RamMatchesFrame() {
    for(int y=0;y<kEpdHeight;++y) for(int x=0;x<kEpdWidth;++x)
        if(ram[y*kEpdWidth+x] != ((current[y*kEpdBytesPerRow+x/8]>>(7-x%8))&1))return false;
    return true;
}
void ClearTrace() { commands.clear(); parameters.clear(); written_bytes=0; refreshes=0; transitions.fill(0); }

void CheckInkMotion()
{
    const auto allow = []() {return true;};
    const auto cancel = []() {return false;};
    const auto try_motion = [&](bool moving, bool (*may_continue)()) {
        return TryRefreshEpdInkMotion(344, 228, 24, 24, moving, may_continue);
    };
    current.fill(0xff);
    // Exercise both directions of a white stroke moving over a black focus.
    for (int y = 228; y < 252; ++y)
        for (int bx = 43; bx <= 45; ++bx) current[y * 50 + bx] = 0;
    current[229 * 50 + 43] = 0x80;
    previous = current;
    for (int y = 0; y < 300; ++y) for (int x = 0; x < 400; ++x)
        ram[y * 400 + x] = (current[y * 50 + x / 8] >> (7 - x % 8)) & 1;
    const auto rest = current;
    const auto draw = [&]() { current[229 * 50 + 43] = 0; current[250 * 50 + 45] = 0x02; };

    ClearTrace();
    draw();
    CHECK(try_motion(true, cancel) == ESP_ERR_NOT_FINISHED);
    CHECK(current == rest && commands.empty());

    // Do not start from a cold panel or a preceding clock window.
    g_last_partial_was_full_frame = false;
    draw();
    CHECK(try_motion(true, allow) == ESP_ERR_NOT_FINISHED);
    CHECK(current == rest && commands.empty());
    g_last_partial_was_full_frame = true;
    busy_level = 0;
    draw();
    CHECK(try_motion(true, allow) == ESP_ERR_NOT_FINISHED);
    CHECK(current == rest && commands.empty());
    busy_level = 1;

    draw();
    current[260 * 50 + 43] = 0;
    CHECK(try_motion(true, allow) == ESP_ERR_NOT_FINISHED);
    CHECK(current == rest && commands.empty());

    // COM7: opening the menu costs one differential. Each presented focus
    // costs another, then its motion and rest each consume one actual pulse.
    g_partial_refreshes_since_full = g_heavy_partials_since_full = 1;
    for (const int x : {84, 136, 188}) {
        ++g_partial_refreshes_since_full;
        ++g_heavy_partials_since_full;
        ClearTrace();
        current[229 * 50 + x / 8] ^= 0x80 >> (x % 8);
        CHECK(TryRefreshEpdInkMotion(x, 228, 24, 24, true, allow) == ESP_OK);
        current = rest;
        CHECK(TryRefreshEpdInkMotion(x, 228, 24, 24, false, allow) == ESP_OK);
        CHECK(refreshes == 2 && previous == rest && RamMatchesFrame());
    }
    CHECK(g_heavy_partials_since_full == kMaxHeavyPartialsBeforeFull);
    ClearTrace();
    draw();
    CHECK(try_motion(true, allow) == ESP_ERR_NOT_FINISHED);
    CHECK(current == rest && commands.empty());

    g_heavy_partials_since_full = 0;
    g_partial_refreshes_since_full = kMaxPartialRefreshesBeforeFull - 1;
    draw();
    CHECK(try_motion(true, allow) == ESP_ERR_NOT_FINISHED);
    CHECK(current == rest && commands.empty());
    g_partial_refreshes_since_full = kMaxPartialRefreshesBeforeFull - 2;
    g_heavy_partials_since_full = kMaxHeavyPartialsBeforeFull - 1;
    draw();
    CHECK(try_motion(true, allow) == ESP_ERR_NOT_FINISHED);
    CHECK(current == rest && commands.empty());
    g_heavy_partials_since_full = kMaxHeavyPartialsBeforeFull - 2;

    draw();
    CHECK(try_motion(true, allow) == ESP_OK);
    CHECK(current == previous && RamMatchesFrame() && refreshes == 1);
    CHECK(window.x0 == 0 && window.x1 == 399 && window.y0 == 0 && window.y1 == 299);
    CHECK(written_bytes == 30000 && !g_rtc_last_frame_crc_valid && g_last_partial_was_full_frame);
    CHECK(transitions[1] == 1 && transitions[2] == 1);  // black->white and white->black
    CHECK(transitions[0] + transitions[3] == 400 * 300 - 2);
    const auto motion = current;

    ClearTrace();
    current = rest;
    CHECK(try_motion(false, cancel) == ESP_ERR_NOT_FINISHED);
    CHECK(current == motion && commands.empty());
    current = rest;
    CHECK(try_motion(false, allow) == ESP_OK);
    CHECK(previous == rest && RamMatchesFrame() && refreshes == 1 && g_rtc_last_frame_crc_valid);
    CHECK(transitions[1] == 1 && transitions[2] == 1);
    CHECK(g_partial_refreshes_since_full == kMaxPartialRefreshesBeforeFull);
    CHECK(g_heavy_partials_since_full == kMaxHeavyPartialsBeforeFull);
    CHECK(written_bytes == 30000 && window.x1 == 399 && window.y1 == 299 && g_last_partial_was_full_frame);

    // Input during RAM writes suppresses the subsequent waveform.
    g_partial_refreshes_since_full = g_heavy_partials_since_full = 0;
    for (const size_t cancel_at : {3200U, 30000U}) {
        static size_t limit;
        limit = cancel_at;
        ClearTrace();
        draw();
        CHECK(try_motion(true, [] { return written_bytes < limit; }) == ESP_ERR_NOT_FINISHED);
        CHECK(current == rest && previous == rest && refreshes == 0 && written_bytes == cancel_at);
        CHECK(g_previous_framebuffer_synced && g_last_partial_was_full_frame);
        // A subsequent foreground submission overwrites even a half-written RAM frame.
        current[40 * 50] ^= 0xff;
        CHECK(SendFramebufferToPanel(true, true) == ESP_OK && RamMatchesFrame());
        current = rest;
        CHECK(SendFramebufferToPanel(true, true) == ESP_OK && RamMatchesFrame());
    }

    ClearTrace();
    draw();
    fail_window_command = true;
    CHECK(try_motion(true, allow) == ESP_FAIL);
    CHECK(!g_previous_framebuffer_synced && !g_epd_rail_powered && !g_rtc_last_frame_crc_valid);
    CHECK(refreshes == 0 && written_bytes == 0);
}

int main() {
    // Include the exact clock window seen at 532897 in the device log, plus
    // panel edges and values requiring both bytes of the X/Y address.
    for(const DirtyRect rect : {DirtyRect{10,19,43,86,true}, {0,0,0,0,true},
                               {32,49,256,299,true}, {0,49,100,101,true}}) {
        current.fill(0xff); previous=current; ram.fill(1); window={};
        for(int y=rect.y_start;y<=rect.y_end;++y)
            for(int x=rect.x_start_byte;x<=rect.x_end_byte;++x)current[y*50+x]=0xa5;
        CHECK(SendDirtyRectToPanel(rect)==ESP_OK);
        CHECK(RamMatchesFrame());
        previous=current;
        // The next Home selection/navigation changes pixels outside the clock.
        for(int y=106;y<=203;++y) for(int x=2;x<49;++x)current[y*50+x]=0x3c;
        ClearTrace();
        CHECK(SendFramebufferToPanel(true,true)==ESP_OK);
        CHECK(RamMatchesFrame());
        CHECK(window.x0==0 && window.x1==399 && window.y0==0 && window.y1==299);
        CHECK(written_bytes==30000 && refreshes==1);
        CHECK(commands==std::vector<uint8_t>({0x50,0xe0,0x83,0x10}));
        previous=current;
        CHECK(SendFramebufferToPanel(true,true)==ESP_OK && RamMatchesFrame());
        // A complete cold refresh also establishes the full target.
        current.fill(0x5a);
        CHECK(SendFramebufferToPanel(false,false)==ESP_OK && RamMatchesFrame());
    }
    // A failed window command or any failed address byte must stop before the
    // DTM1 write and display trigger, so callers cannot acknowledge a bad frame.
    for(int failure=-1;failure<9;++failure) {
        ClearTrace(); fail_window_command=(failure==-1); fail_window_data=failure;
        CHECK(SendFramebufferToPanel(true,true)==ESP_FAIL);
        CHECK(written_bytes==0 && refreshes==0);
        CHECK(std::find(commands.begin(),commands.end(),0x10)==commands.end());
    }
    fail_window_command=false; fail_window_data=-1;
    ClearTrace(); CHECK(SendFramebufferToPanel(true,false)==ESP_OK && RamMatchesFrame());
    CHECK(written_bytes==30000 && refreshes==1);
    CheckInkMotion();
    std::printf("EPD refresh windows: %d checks PASS (production SPI paths, NOT HIL)\n",checks);
}
