// Portable core of Temp-Watcher: data types, recording, stop logic, report output, workload.
// Nothing in here touches an OS API, so the whole file is covered by `temp_watcher --tests`
// on every platform.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <string>
#include <thread>
#include <vector>

using Clock = std::chrono::steady_clock;

constexpr double kLimitC     = 90.0;    // stop when any temperature exceeds this
constexpr double kMaxSeconds = 120.0;   // ...or after this long
constexpr int    kSampleMs   = 500;
constexpr double kNaN        = std::numeric_limits<double>::quiet_NaN();

enum Group { G_TEMP, G_CLOCK, G_UTIL, G_POWER, G_VOLT, G_LIMIT, G_FAN, G_COUNT };
struct GroupInfo { const wchar_t* title; const wchar_t* unit; };
inline const GroupInfo kGroups[G_COUNT] = {
    {L"Temperature", L"°C"}, {L"Clocks", L" MHz"}, {L"Load", L"%"}, {L"Power", L" W"},
    {L"Voltage", L" V"}, {L"Throttle / limits", L"%"}, {L"Fans", L" RPM"}};

struct Reading { Group group; std::wstring name; double value; };

// ------------------------------------------------------------------ UTF-8 <-> wstring
inline std::string toUtf8(const std::wstring& w) {
    std::string o;
    for (size_t i = 0; i < w.size(); ++i) {
        uint32_t c = (uint32_t)w[i];
        if (sizeof(wchar_t) == 2 && c >= 0xD800 && c < 0xDC00 && i + 1 < w.size()) {
            uint32_t d = (uint32_t)w[i + 1];
            if (d >= 0xDC00 && d < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00); ++i; }
        }
        if (c < 0x80) o += (char)c;
        else if (c < 0x800) { o += (char)(0xC0 | (c >> 6)); o += (char)(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) { o += (char)(0xE0 | (c >> 12)); o += (char)(0x80 | ((c >> 6) & 0x3F)); o += (char)(0x80 | (c & 0x3F)); }
        else { o += (char)(0xF0 | (c >> 18)); o += (char)(0x80 | ((c >> 12) & 0x3F)); o += (char)(0x80 | ((c >> 6) & 0x3F)); o += (char)(0x80 | (c & 0x3F)); }
    }
    return o;
}

inline std::wstring fromUtf8(const std::string& s) {
    std::wstring w;
    auto put = [&](uint32_t c) {
        if (sizeof(wchar_t) == 2 && c > 0xFFFF) {
            c -= 0x10000;
            w += (wchar_t)(0xD800 + (c >> 10));
            w += (wchar_t)(0xDC00 + (c & 0x3FF));
        } else w += (wchar_t)c;
    };
    for (size_t i = 0; i < s.size();) {
        unsigned char b = (unsigned char)s[i];
        int len = b < 0x80 ? 1 : (b >> 5) == 6 ? 2 : (b >> 4) == 14 ? 3 : (b >> 3) == 30 ? 4 : 0;
        if (len == 0 || i + len > s.size()) { put(0xFFFD); ++i; continue; }
        uint32_t c = len == 1 ? b : b & (0xFF >> (len + 1));
        bool bad = false;
        for (int k = 1; k < len; ++k) {
            unsigned char cb = (unsigned char)s[i + k];
            if ((cb >> 6) != 2) { bad = true; break; }
            c = (c << 6) | (cb & 0x3F);
        }
        if (bad) { put(0xFFFD); ++i; continue; }
        put(c);
        i += len;
    }
    return w;
}

// ------------------------------------------------------------------ recording
struct Series { Group group; std::wstring name; std::vector<double> v; };   // v: one per sample, NaN = missing

struct Recorder {
    std::vector<double> t;
    std::vector<Series> series;
    std::map<std::wstring, size_t> index;

    void add(double time, std::vector<Reading>& rs) {
        // Disambiguate duplicate names within one poll ("x", "x #2", ...).
        std::map<std::wstring, int> seen;
        for (auto& r : rs) {
            int n = ++seen[std::to_wstring(r.group) + L"|" + r.name];
            if (n > 1) r.name += L" #" + std::to_wstring(n);
        }
        t.push_back(time);
        for (auto& s : series) s.v.push_back(kNaN);
        for (auto& r : rs) {
            std::wstring key = std::to_wstring(r.group) + L"|" + r.name;
            auto it = index.find(key);
            if (it == index.end()) {   // sensor first seen now: back-fill earlier samples with NaN
                it = index.emplace(key, series.size()).first;
                series.push_back({r.group, r.name, std::vector<double>(t.size(), kNaN)});
            }
            series[it->second].v.back() = r.value;
        }
    }
    static double peak(const Series& s) {
        double m = -1e300;
        for (double v : s.v) if (std::isfinite(v)) m = std::max(m, v);
        return m;
    }
};

// ------------------------------------------------------------------ stop logic
inline const Reading* hottestTemp(const std::vector<Reading>& rs) {
    const Reading* hot = nullptr;
    for (auto& r : rs) if (r.group == G_TEMP && (!hot || r.value > hot->value)) hot = &r;
    return hot;
}

struct StopDecision { bool stop = false; std::string reason, hotName; double hotValue = 0; };

// Temperature check first, then the time limit (a sensor over the limit always wins).
inline StopDecision evaluateStop(double now, const std::vector<Reading>& rs,
                                 double limitC = kLimitC, double maxSeconds = kMaxSeconds) {
    StopDecision d;
    if (const Reading* hot = hottestTemp(rs)) {
        if (hot->value > limitC) {
            d.stop = true;
            d.reason = "stopped: a sensor exceeded " + std::to_string((int)limitC) + " C";
            d.hotName = toUtf8(hot->name);
            d.hotValue = hot->value;
            return d;
        }
    }
    if (now >= maxSeconds) { d.stop = true; d.reason = "stopped: reached " + std::to_string((int)maxSeconds) + " s"; }
    return d;
}

// ------------------------------------------------------------------ helpers
inline double niceStep(double range, int target) {
    double raw = std::max(range, 1e-9) / target, p = std::pow(10.0, std::floor(std::log10(raw))), f = raw / p;
    return (f < 1.5 ? 1 : f < 3.5 ? 2 : f < 7.5 ? 5 : 10) * p;
}

inline unsigned workerCount(unsigned logicalCores) { return logicalCores > 1 ? logicalCores - 1 : 1; }

// Parses one line of the OpenHardwareMonitorLib bridge protocol:
//   S <TAB> hwType <TAB> hardware <TAB> sensorType <TAB> sensor <TAB> value
// Returns true and fills `out` if it is a sensor we graph. For temperatures, `tempHwType` receives the
// hardware type (so the caller can tell which hardware reported a usable temperature).
inline bool parseOhmLine(const std::string& line, Reading& out, std::string& tempHwType) {
    if (line.rfind("S\t", 0) != 0) return false;
    std::vector<std::string> f;
    size_t a = 0;
    for (;;) {
        size_t b = line.find('\t', a);
        f.push_back(line.substr(a, b == std::string::npos ? b : b - a));
        if (b == std::string::npos) break;
        a = b + 1;
    }
    if (f.size() != 6) return false;
    char* end = nullptr;
    double v = std::strtod(f[5].c_str(), &end);
    if (end == f[5].c_str()) return false;
    const std::string &hwType = f[1], &sType = f[3];
    Group g;
    if (sType == "Temperature") {
        if (f[4].find("Distance") != std::string::npos || f[4].find("TjMax") != std::string::npos) return false;
        if (!(v > 0 && v <= 200)) return false;   // 0 = driver not loaded / sensor unavailable
        g = G_TEMP;
        tempHwType = hwType;
    } else if (sType == "Clock")   g = G_CLOCK;
    else if (sType == "Load")      g = G_UTIL;
    else if (sType == "Power")     g = G_POWER;
    else if (sType == "Voltage")   g = G_VOLT;
    else if (sType == "Fan")       g = G_FAN;
    else return false;
    out = {g, fromUtf8(f[2]) + L" - " + fromUtf8(f[4]), v};
    return true;
}

// ------------------------------------------------------------------ report output (CSV / HTML)
inline std::string toCsv(const Recorder& rec) {
    std::string o = "time_s";
    for (auto& s : rec.series) o += ",\"" + toUtf8(kGroups[s.group].title) + ": " + toUtf8(s.name) + "\"";
    o += "\n";
    char b[32];
    for (size_t i = 0; i < rec.t.size(); ++i) {
        std::snprintf(b, sizeof b, "%.2f", rec.t[i]);
        o += b;
        for (auto& s : rec.series) {
            o += ",";
            if (std::isfinite(s.v[i])) { std::snprintf(b, sizeof b, "%.2f", s.v[i]); o += b; }
        }
        o += "\n";
    }
    return o;
}

inline std::string jsonString(const std::string& s) {
    std::string o = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += (char)c; }
        else if (c < 0x20) o += ' ';
        else o += (char)c;
    }
    return o + "\"";
}

// Self-contained HTML page with one tab (chart) per sensor group. Used on Linux/macOS, where there is no
// native window; also covered by the tests everywhere.
inline std::string renderHtml(const Recorder& rec, const std::wstring& header) {
    auto num = [](double d) {
        if (!std::isfinite(d)) return std::string("null");
        char b[32];
        std::snprintf(b, sizeof b, "%.2f", d);
        return std::string(b);
    };
    std::string d = "{\"limit\":" + std::to_string((int)kLimitC) + ",\"header\":" + jsonString(toUtf8(header)) + ",\"groups\":[";
    for (int g = 0; g < G_COUNT; ++g)
        d += std::string(g ? "," : "") + "{\"title\":" + jsonString(toUtf8(kGroups[g].title)) + ",\"unit\":" +
             jsonString(toUtf8(kGroups[g].unit)) + "}";
    d += "],\"t\":[";
    for (size_t i = 0; i < rec.t.size(); ++i) d += (i ? "," : "") + num(rec.t[i]);
    d += "],\"series\":[";
    for (size_t k = 0; k < rec.series.size(); ++k) {
        d += std::string(k ? "," : "") + "{\"g\":" + std::to_string((int)rec.series[k].group) + ",\"name\":" +
             jsonString(toUtf8(rec.series[k].name)) + ",\"v\":[";
        for (size_t i = 0; i < rec.series[k].v.size(); ++i) d += (i ? "," : "") + num(rec.series[k].v[i]);
        d += "]}";
    }
    d += "]}";

    static const char* head = R"HTML(<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Temp-Watcher results</title>
<style>
:root{--bg:#fff;--fg:#1c1f26;--mut:#6b7280;--grid:#e5e7eb;--card:#f6f7f9;--warn:#dc2626;--acc:#2f5fd0}
@media(prefers-color-scheme:dark){:root{--bg:#14161a;--fg:#e6e8ec;--mut:#9aa1ad;--grid:#2a2e36;--card:#1d2026;--warn:#f87171;--acc:#4a78e0}}
body{margin:0;padding:16px;background:var(--bg);color:var(--fg);font:14px/1.4 system-ui,Segoe UI,sans-serif}
.wrap{max-width:1250px;margin:0 auto}.sub{color:var(--mut);margin:4px 0 12px}
.tabs{display:flex;flex-wrap:wrap;gap:6px;margin-bottom:10px}
.tab{padding:6px 14px;border-radius:6px;background:var(--card);cursor:pointer;border:0;color:var(--fg);font:inherit}
.tab.on{background:var(--acc);color:#fff}
canvas{width:100%;height:520px;display:block;background:var(--card);border-radius:8px}
.legend{display:flex;flex-wrap:wrap;gap:6px;margin-top:10px}
.chip{display:flex;gap:6px;align-items:center;padding:3px 9px;border-radius:999px;background:var(--card);cursor:pointer;font-size:12px;user-select:none}
.chip.off{opacity:.4}.chip.hot{outline:1px solid var(--warn)}.dot{width:10px;height:10px;border-radius:50%}
#tip{position:fixed;pointer-events:none;display:none;background:var(--bg);border:1px solid var(--grid);padding:5px 9px;border-radius:6px;font-size:12px}
</style></head><body><div class="wrap"><h1 style="font-size:20px;margin:0">Temp-Watcher results</h1>
<div class="sub" id="sub"></div><div class="tabs" id="tabs"></div><canvas id="c"></canvas><div class="legend" id="leg"></div></div>
<div id="tip"></div><script>
const D=)HTML";
    static const char* tail = R"HTML(;
const cv=document.getElementById('c'),ctx=cv.getContext('2d'),tip=document.getElementById('tip');
const dark=()=>matchMedia('(prefers-color-scheme:dark)').matches;
const col=i=>`hsl(${(i*137.508)%360} 65% ${dark()?62:42}%)`;
const css=n=>getComputedStyle(document.documentElement).getPropertyValue(n);
const on=D.series.map(()=>true);
const groups=[...new Set(D.series.map(s=>s.g))];let cur=groups[0];
document.getElementById('sub').textContent=D.header;
const peak=s=>Math.max(...s.v.filter(x=>x!==null));
function build(){
 const tabs=document.getElementById('tabs');tabs.innerHTML='';
 groups.forEach(g=>{const b=document.createElement('button');b.className='tab'+(g===cur?' on':'');
  b.textContent=D.groups[g].title;b.onclick=()=>{cur=g;build();draw()};tabs.appendChild(b)});
 const leg=document.getElementById('leg');leg.innerHTML='';
 D.series.forEach((s,i)=>{if(s.g!==cur)return;const c=document.createElement('div');
  c.className='chip'+(on[i]?'':' off')+(s.g===0&&peak(s)>D.limit?' hot':'');
  c.innerHTML=`<span class="dot" style="background:${col(i)}"></span>${s.name} <b>${peak(s).toFixed(1)}${D.groups[s.g].unit}</b>`;
  c.onclick=()=>{on[i]=!on[i];build();draw()};leg.appendChild(c)});
}
let M={l:56,r:16,t:14,b:30},W,H,y0,y1,x1;
const X=t=>M.l+t/x1*(W-M.l-M.r),Y=v=>H-M.b-(v-y0)/(y1-y0)*(H-M.t-M.b);
function nice(r,n){const raw=Math.max(r,1e-9)/n,p=Math.pow(10,Math.floor(Math.log10(raw))),f=raw/p;return(f<1.5?1:f<3.5?2:f<7.5?5:10)*p}
function draw(hl){
 const dpr=devicePixelRatio||1;W=cv.clientWidth;H=cv.clientHeight;cv.width=W*dpr;cv.height=H*dpr;
 ctx.setTransform(dpr,0,0,dpr,0,0);ctx.clearRect(0,0,W,H);
 let lo=1e9,hi=-1e9;D.series.forEach((s,i)=>{if(s.g===cur&&on[i])s.v.forEach(x=>{if(x!==null){lo=Math.min(lo,x);hi=Math.max(hi,x)}})});
 if(lo>hi){lo=0;hi=100}if(cur===0)hi=Math.max(hi,D.limit+2);if(hi-lo<4){hi+=2;lo-=2}
 const st=nice(hi-lo,7);y0=Math.floor((lo-(hi-lo)*.05)/st)*st;if(cur!==0&&lo>=0&&y0<0)y0=0;y1=Math.ceil((hi+(hi-lo)*.05)/st)*st;
 x1=Math.max(D.t[D.t.length-1],1);
 ctx.font='12px system-ui';ctx.fillStyle=css('--mut');ctx.strokeStyle=css('--grid');ctx.lineWidth=1;
 for(let v=y0;v<=y1+1e-9;v+=st){const y=Y(v);ctx.beginPath();ctx.moveTo(M.l,y);ctx.lineTo(W-M.r,y);ctx.stroke();
  ctx.textAlign='right';ctx.fillText(+v.toFixed(2),M.l-6,y+4)}
 const xs=nice(x1,10);for(let t=0;t<=x1;t+=xs){ctx.textAlign='center';ctx.fillText(t+'s',X(t),H-10)}
 if(cur===0){ctx.save();ctx.strokeStyle=css('--warn');ctx.setLineDash([6,4]);ctx.beginPath();ctx.moveTo(M.l,Y(D.limit));
  ctx.lineTo(W-M.r,Y(D.limit));ctx.stroke();ctx.restore();ctx.fillStyle=css('--warn');ctx.textAlign='left';
  ctx.fillText(D.limit+'° limit',M.l+4,Y(D.limit)-5)}
 D.series.forEach((s,i)=>{if(s.g!==cur||!on[i])return;ctx.strokeStyle=col(i);ctx.lineWidth=hl===i?3:1.5;
  ctx.globalAlpha=hl===undefined||hl===i?1:.25;ctx.beginPath();let pen=false;
  s.v.forEach((v,k)=>{if(v===null){pen=false;return}pen?ctx.lineTo(X(D.t[k]),Y(v)):ctx.moveTo(X(D.t[k]),Y(v));pen=true});
  ctx.stroke();ctx.globalAlpha=1});
}
cv.onmousemove=e=>{const r=cv.getBoundingClientRect(),mx=e.clientX-r.left,my=e.clientY-r.top;
 const t=(mx-M.l)/(W-M.l-M.r)*x1;let k=0,bd=1e9;D.t.forEach((tt,j)=>{if(Math.abs(tt-t)<bd){bd=Math.abs(tt-t);k=j}});
 let bi=-1,bdist=25;D.series.forEach((s,i)=>{if(s.g!==cur||!on[i]||s.v[k]===null)return;const d=Math.abs(Y(s.v[k])-my);if(d<bdist){bdist=d;bi=i}});
 if(bi<0){tip.style.display='none';draw();return}draw(bi);const s=D.series[bi];
 tip.style.display='block';tip.style.left=e.clientX+14+'px';tip.style.top=e.clientY+14+'px';
 tip.innerHTML=`<b style="color:${col(bi)}">${s.name}</b><br>${s.v[k]}${D.groups[s.g].unit} at ${D.t[k]} s`};
cv.onmouseleave=()=>{tip.style.display='none';draw()};
addEventListener('resize',()=>draw());build();draw();
</script></body></html>
)HTML";
    return std::string(head) + d + tail;
}

// A small synthetic data set: used by --demo and by the tests.
inline Recorder makeDemoRecorder() {
    Recorder demo;
    for (int k = 0; k < 240; ++k) {
        std::vector<Reading> r;
        r.push_back({G_TEMP, L"Demo CPU", 40 + k * 0.2 + std::sin(k / 9.0) * 3});
        r.push_back({G_TEMP, L"Demo GPU", 45 + std::sin(k / 20.0) * 8});
        r.push_back({G_CLOCK, L"Demo core 0", 4200 + std::sin(k / 5.0) * 300});
        r.push_back({G_UTIL, L"Demo core 0", 100});
        demo.add(k * 0.5, r);
    }
    return demo;
}

// ------------------------------------------------------------------ workload
// Starts `n` threads that burn CPU with pointless math until stopAndJoin().
// `pin(core)` (optional) is called inside each worker with the core index it should use.
class Workload {
public:
    ~Workload() { stopAndJoin(); }

    void start(unsigned n, std::function<void(int)> pin = nullptr, int firstCore = 1) {
        stop_ = false;
        for (unsigned i = 0; i < n; ++i)
            pool_.emplace_back([this, i, pin, firstCore] {
                if (pin) pin(firstCore + (int)i);
                double x = 0.1 + i;
                while (!stop_.load(std::memory_order_relaxed)) {
                    for (int k = 0; k < 20000; ++k) {
                        x = std::sin(x) * std::cos(x) + std::sqrt(x * x + 1.0) + std::atan(x);
                        x = std::fmod(x, 1000.0);
                    }
                    sink_.store(x, std::memory_order_relaxed);   // keep the optimizer honest
                    batches_.fetch_add(1, std::memory_order_relaxed);
                }
            });
    }
    void stopAndJoin() {
        stop_ = true;
        for (auto& t : pool_) if (t.joinable()) t.join();
        pool_.clear();
    }
    size_t threads() const { return pool_.size(); }
    uint64_t batches() const { return batches_.load(std::memory_order_relaxed); }

private:
    std::atomic<bool> stop_{false};
    std::atomic<double> sink_{0.0};
    std::atomic<uint64_t> batches_{0};
    std::vector<std::thread> pool_;
};
