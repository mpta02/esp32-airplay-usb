// http_audio_stream — Gateway-Ausgabe: HTTP-Audio-Stream (Icecast/Internetradio-artig)
//
// Siehe http_audio_stream.h. Kernpunkte:
//   - Ringpuffer mit monotonem head_-Zähler; jeder Client hat einen eigenen
//     Cursor (ClientState) in clients_.
//   - Backpressure: play()/ring_write_ wartet höchstens timeout_ms, wenn der
//     Puffer voll ist und Clients lauschen; ohne Clients wird verworfen, damit
//     die Pipeline (z.B. AirPlay-Empfang) nie steht.
//   - Langsame Clients (mehr als ring_capacity_ zurück) werden getrennt.
//   - Optional Basic-Auth über stream_password.
//   - Software-Volume/-Mute für 16-Bit-PCM wird in play_internal angewandt.

#include "http_audio_stream.h"

#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include <strings.h>

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <esp_timer.h>
#include <lwip/sockets.h>

namespace esphome::http_audio_stream {

ESPHOME_LOG_TAG(TAG, "http_audio_stream");

static constexpr uint32_t STATS_INTERVAL_MS = 30000;
static constexpr uint32_t HEADER_READ_TIMEOUT_MS = 10000;
static constexpr uint32_t SEND_TIMEOUT_MS = 5000;
static constexpr size_t MAX_REQUEST_BYTES = 4096;
static constexpr size_t CHUNK_BYTES = 16384;  // max. Audio pro HTTP-Chunk
static constexpr uint32_t SERVER_TASK_STACK = 4096;
static constexpr uint32_t CLIENT_TASK_STACK = 8192;
static constexpr UBaseType_t TASK_PRIORITY = 4;
static constexpr uint32_t DEFAULT_WRITE_TIMEOUT_MS = 100;

namespace {

// Heap-Slot für den xTaskCreate-Parameter (Speaker + Client-fd).
struct ClientSlot {
  HttpAudioStreamSpeaker *speaker;
  int fd;
};

// ----- Basis64 (nur Decoding wird für Basic-Auth gebraucht) ---------------
const char B64_TABLE[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

bool base64_decode(const std::string &in, std::string &out) {
  out.clear();
  int val = 0, bits = -1;
  for (char c : in) {
    if (c == '=' || c == '\r' || c == '\n') break;
    const char *pos = (const char *)memchr(B64_TABLE, c, 64);
    if (!pos) return false;
    val = (val << 6) | (int)(pos - B64_TABLE);
    bits += 6;
    if (bits >= 0) {
      out.push_back((char)((val >> bits) & 0xFF));
      bits -= 8;
    }
  }
  return true;
}

// ----- HTTP-Hilfen ------------------------------------------------------
// Case-insensitives Nachschlagen eines Header-Werts; headers darf die
// Request-/Statuszeile enthalten (wird Zeile für Zeile geprüft).
bool header_contains(const std::string &headers, const char *name, std::string &value) {
  const size_t nlen = strlen(name);
  size_t i = 0;
  while (i < headers.size()) {
    const size_t line_end = headers.find("\r\n", i);
    const size_t stop = (line_end == std::string::npos) ? headers.size() : line_end;
    if (stop > i + nlen + 1 && strncasecmp(headers.data() + i, name, nlen) == 0 && headers[i + nlen] == ':') {
      size_t v = i + nlen + 1;
      while (v < stop && (headers[v] == ' ' || headers[v] == '\t')) v++;
      value = headers.substr(v, stop - v);
      return true;
    }
    if (line_end == std::string::npos) break;
    i = line_end + 2;
  }
  return false;
}

ssize_t send_all(int fd, const void *data, size_t len) {
  const char *p = (const char *)data;
  size_t left = len;
  while (left > 0) {
    const ssize_t n = ::send(fd, p, left, 0);
    if (n <= 0) return -1;  // Timeout/Fehler -> Client_raus
    p += n;
    left -= (size_t)n;
  }
  return (ssize_t)len;
}

}  // namespace

// ----- Ringpuffer ------------------------------------------------------------

bool HttpAudioStreamSpeaker::ensure_ring_() {
  uint32_t cap = 1;
  while (cap < this->ring_size_request_) cap <<= 1;
  if (cap < 65536) cap = 65536;  // Validator erzwingt mindestens 64 KiB
  if (this->ring_capacity_ != cap) {
    this->ring_.assign(cap, 0);
    this->ring_capacity_ = cap;
    this->head_ = 0;
  }
  return true;
}

std::shared_ptr<HttpAudioStreamSpeaker::ClientState> HttpAudioStreamSpeaker::register_client_() {
  auto state = std::make_shared<ClientState>();
  state->cursor = this->head_.load(std::memory_order_relaxed);  // live beim Connect
  std::lock_guard<std::mutex> lock(this->ring_mutex_);
  this->clients_.push_back(state);
  return state;
}

void HttpAudioStreamSpeaker::unregister_client_(const std::shared_ptr<ClientState> &client) {
  std::lock_guard<std::mutex> lock(this->ring_mutex_);
  for (auto it = this->clients_.begin(); it != this->clients_.end(); ++it) {
    if (*it == client) {
      this->clients_.erase(it);
      break;
    }
  }
  this->ring_cv_.notify_all();
}

size_t HttpAudioStreamSpeaker::ring_write_(const uint8_t *data, size_t length, uint32_t timeout_ms) {
  if (length == 0) return 0;
  std::unique_lock<std::mutex> lock(this->ring_mutex_);
  const uint32_t deadline = millis() + timeout_ms;
  bool has_clients = !this->clients_.empty();
  while (has_clients) {
    const uint64_t head = this->head_.load(std::memory_order_relaxed);
    // Ältester Client-Cursor begrenzt den nutzbaren Bereich.
    uint64_t oldest = head;
    for (const auto &c : this->clients_) {
      const uint64_t cur = c->cursor.load(std::memory_order_relaxed);
      if (cur < oldest) oldest = cur;
    }
    const uint64_t used = head - oldest;
    if (used + length <= this->ring_capacity_) break;  // Platz genug
    const int64_t remaining = (int64_t)deadline - (int64_t)millis();
    if (remaining <= 0) return 0;  // Timeout -> kurzer Write an die Pipeline
    this->ring_cv_.wait_for(lock, std::chrono::milliseconds(remaining));
    has_clients = !this->clients_.empty();
  }
  if (this->clients_.empty()) {
    // Ohne Zuhörer verwerfen: die Pipeline soll nicht stallen.
    this->head_.fetch_add(length, std::memory_order_release);
    this->bytes_discarded_.fetch_add(length, std::memory_order_relaxed);
    return length;
  }
  // Schreiben (wrap-aware). head_ wird unter dem Lock fortgeschrieben.
  const uint64_t head = this->head_.load(std::memory_order_relaxed);
  size_t off = 0;
  while (off < length) {
    const uint64_t pos = (head + off) & (this->ring_capacity_ - 1);
    const size_t chunk = std::min<size_t>(length - off, this->ring_capacity_ - pos);
    memcpy(this->ring_.data() + pos, data + off, chunk);
    off += chunk;
  }
  this->head_.store(head + length, std::memory_order_release);
  this->ring_cv_.notify_all();
  return length;
}

// ----- speaker::Speaker ---------------------------------------------------------

void HttpAudioStreamSpeaker::start() {
  ESP_LOGI(TAG, "Stream läuft (%zu Hz, %zu Ch, Port %u, Mount %s)", this->stream_info_.get_sample_rate(),
           this->stream_info_.get_channels(), this->port_, this->mount_.c_str());
  this->state_ = speaker::STATE_RUNNING;
}

void HttpAudioStreamSpeaker::stop() {
  ESP_LOGI(TAG, "Stream gestoppt");
  this->state_ = speaker::STATE_STOPPED;
  this->ring_cv_.notify_all();
}

void HttpAudioStreamSpeaker::finish() { this->stop(); }
void HttpAudioStreamSpeaker::drain() { this->stop(); }

bool HttpAudioStreamSpeaker::has_buffered_data() const { return false; }  // Live-Stream
bool HttpAudioStreamSpeaker::has_unplayed_audio() const { return false; }

size_t HttpAudioStreamSpeaker::play(const uint8_t *data, size_t length, TickType_t ticks_to_wait) {
  uint32_t timeout_ms = DEFAULT_WRITE_TIMEOUT_MS;
  if (ticks_to_wait != 0 && ticks_to_wait != portMAX_DELAY) {
    timeout_ms = (uint32_t)pdTICKS_TO_MS(ticks_to_wait);
    if (timeout_ms == 0) timeout_ms = 1;
  } else if (ticks_to_wait == portMAX_DELAY) {
    timeout_ms = 1000;  // nie ewig blocken
  }
  return this->play_internal(data, length, timeout_ms);
}

size_t HttpAudioStreamSpeaker::play(const uint8_t *data, size_t length) {
  return this->play_internal(data, length, DEFAULT_WRITE_TIMEOUT_MS);
}

size_t HttpAudioStreamSpeaker::play_internal(const uint8_t *data, size_t length, uint32_t timeout_ms) {
  // Formatprüfung: die Pipeline liefert genau das konfigurierte Format
  // (stream limits sind fixiert); Mismatch nur als Fallback loggen.
  const auto &info = this->get_audio_stream_info();
  if (info != this->stream_info_) {
    if (!this->format_error_logged_.exchange(true)) {
      ESP_LOGE(TAG, "Format-Mismatch: Pipeline liefert %zu Hz/%zu Ch/%zu bit, konfiguriert %zu Hz/%zu Ch/%zu bit",
               info.get_sample_rate(), info.get_channels(), info.get_bits_per_sample(),
               this->stream_info_.get_sample_rate(), this->stream_info_.get_channels(),
               this->stream_info_.get_bits_per_sample());
    }
    return 0;
  }
  if (length == 0) return 0;

  // Software-Volume/-Mute für 16-Bit-PCM.
  const bool silent = this->is_silent_();
  const bool scale = !silent && this->volume_ < 0.999f && this->stream_info_.get_bits_per_sample() == 16;
  const uint8_t *out_data = data;
  std::vector<uint8_t> scratch;
  if (silent) {
    scratch.assign(length, 0);
    out_data = scratch.data();
  } else if (scale) {
    scratch.resize(length);
    const int16_t *src = (const int16_t *)data;
    int16_t *dst = (int16_t *)scratch.data();
    const size_t samples = length / 2;
    const float vol = this->volume_;
    for (size_t i = 0; i < samples; i++) {
      const int32_t v = (int32_t)src[i] * vol;
      dst[i] = (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
    }
    out_data = scratch.data();
  }

  const size_t written = this->ring_write_(out_data, length, timeout_ms);
  if (written > 0) {
    // Fortschritt an die Media-Pipeline melden (like usb_audio/i2s).
    const uint32_t frames = (uint32_t)(written / (this->stream_info_.get_bits_per_sample() / 8 *
                                                 this->stream_info_.get_channels()));
    this->audio_output_callback_.call(frames, (int64_t)esp_timer_get_time());
  }
  return written;
}

void HttpAudioStreamSpeaker::dump_config() {
  ESP_LOGCONFIG(TAG,
                "HTTP-Audio-Stream (Gateway):\n"
                "  Port: %u\n"
                "  Mount: %s\n"
                "  Format: %" PRIu32 " Hz, %zu Ch, %zu bit\n"
                "  Ringpuffer: %" PRIu32 " B\n"
                "  Max. Clients: %u\n"
                "  Auth: %s\n"
                "  URL: http://<IP>:%u%s",
                this->port_, this->mount_.c_str(), this->stream_info_.get_sample_rate(),
                this->stream_info_.get_channels(), this->stream_info_.get_bits_per_sample(),
                this->ring_capacity_, this->max_clients_, this->password_.empty() ? "keine" : "Basic", this->port_,
                this->mount_.c_str());
}

void HttpAudioStreamSpeaker::setup() {
  this->ensure_ring_();
  xTaskCreatePinnedToCore(
      [](void *arg) {
        ((HttpAudioStreamSpeaker *)arg)->server_task_();
        vTaskDelete(NULL);
      },
      "http_strm", SERVER_TASK_STACK, this, TASK_PRIORITY, nullptr, 1);
}

void HttpAudioStreamSpeaker::loop() {
  static uint32_t last_stats = 0;
  const uint32_t now = millis();
  if (now - last_stats >= STATS_INTERVAL_MS) {
    last_stats = now;
    if (this->clients_active_.load() > 0 || this->bytes_sent_.load() > 0) {
      ESP_LOGI(TAG, "Clients: %u (gesamt %" PRIu64 ", langsam getrennt %" PRIu64 "), gesendet: %" PRIu64
                    " B, verworfen: %" PRIu64 " B",
               this->clients_active_.load(), this->clients_total_.load(), this->clients_slow_.load(),
               this->bytes_sent_.load(), this->bytes_discarded_.load());
    }
  }
}

// ----- HTTP-Server ---------------------------------------------------------------

void HttpAudioStreamSpeaker::server_task_() {
  for (;;) {
    const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
      ESP_LOGW(TAG, "socket() fehlgeschlagen (errno %d), Retry in 5 s", errno);
      vTaskDelay(pdMS_TO_TICKS(5000));
      continue;
    }
    const int one = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(this->port_);
    if (::bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        ::listen(listen_fd, this->max_clients_ + 2) < 0) {
      ESP_LOGW(TAG, "bind/listen Port %u fehlgeschlagen (errno %d), Retry in 5 s", this->port_, errno);
      ::close(listen_fd);
      vTaskDelay(pdMS_TO_TICKS(5000));
      continue;
    }
    ESP_LOGI(TAG, "HTTP-Audio-Stream lauscht auf Port %u (Mount %s)", this->port_, this->mount_.c_str());
    bool accept_failed = false;
    while (!accept_failed) {
      struct sockaddr_in client {};
      socklen_t len = sizeof(client);
      const int fd = ::accept(listen_fd, (struct sockaddr *)&client, &len);
      if (fd < 0) {
        if (errno == EINTR) continue;
        // RESILIENZ: niemals den Server dauerhaft totstellen (z.B. EMFILE bei
        // Socket-Knappheit): loggen, 1 s Backoff, weiterprobieren. Der Listen-
        // Socket bleibt offen; sobald wieder fds frei sind, laeuft der
        // Server weiter, statt bis zum Reboot tot zu sein.
        ESP_LOGW(TAG, "accept() fehlgeschlagen (errno %d) — Retry in 1 s", errno);
        vTaskDelay(pdMS_TO_TICKS(1000));
        continue;
        // (Schleife bleibt offen: kein break, kein Task-Ende.)
      }
      if (this->clients_active_.load() >= this->max_clients_) {
        ESP_LOGW(TAG, "Max. Clients (%u) erreicht — Verbindung abgelehnt", this->max_clients_);
        ::close(fd);
        continue;
      }
      this->clients_active_.fetch_add(1);
      this->clients_total_.fetch_add(1);
      // xTaskCreate trägt nur einen void*-Parameter: Speaker + fd in einen
      // Heap-Slot packen; der Client-Task gibt ihn am Ende frei.
      auto *slot = new ClientSlot{this, fd};
      if (xTaskCreate(
              [](void *arg) {
                auto *s = (ClientSlot *)arg;
                auto *self = s->speaker;
                const int client_fd = s->fd;
                delete s;
                self->client_task_body_(client_fd);
                vTaskDelete(NULL);
              },
              "http_cli", CLIENT_TASK_STACK, slot, TASK_PRIORITY, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Client-Task konnte nicht gestartet werden");
        delete slot;
        this->clients_active_.fetch_sub(1);
        ::close(fd);
      }
    }
    ::close(listen_fd);
  }
}

// ----- Mini-Web-UI (Player-Seite fuer "/") -----------------------------
// Wird als Raw-String-Literal eingebettet; kein separates FS-Partition-Image noetig.
// Der Browser de-chunked fetch() transparently, deshalb liest das JS einfach
// den Rohe-PCM-Stream (44-B-Header ueberspringen, dann Int16-LE Stereo).
static const char INDEX_HTML[] = R"WEBUI(<!doctype html><html lang="de"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>AirPlay Stream Gateway</title>
<style>
:root{color-scheme:dark}
body{font-family:system-ui,sans-serif;background:#14161a;color:#eee;display:flex;flex-direction:column;align-items:center;gap:.9em;padding:2em 1em;margin:0}
h1{font-size:1.3em;margin:0}
button{font-size:1.3em;padding:.55em 2.2em;border-radius:2em;border:0;background:#d33;color:#fff;cursor:pointer}
button:disabled{background:#444;cursor:default}
#status{font-family:monospace;color:#8d8;min-height:1.4em;text-align:center}
canvas{width:min(92vw,640px);height:90px;background:#000;border-radius:8px}
small{color:#999;text-align:center}
a{color:#6cf}
</style></head><body>
<h1>&#128266; AirPlay Stream Gateway</h1>
<p style="margin:.2rem 0 1rem"><a href="/debug" style="color:#7ad">Status &amp; Debug &rarr;</a></p>
<small>ESP32-S3 &middot; 44.1 kHz &middot; PCM 16-bit &middot; Stereo &mdash; Rohstream: <a href="/stream.wav">/stream.wav</a></small>
<button id="btn">&#9654; Play</button>
<div id="status">bereit &mdash; am Board AirPlay-ton abspielen, dann Play druecken</div>
<canvas id="meter" width="640" height="90"></canvas>
<small id="stats"></small>
<script>
const btn=document.getElementById('btn'),st=document.getElementById('status'),statsEl=document.getElementById('stats');
const cv=document.getElementById('meter'),cx=cv.getContext('2d');
let ac=null,sp=null,analyser=null,running=false,authHeader=null,bufQ=[];
function setStat(s){st.textContent=s}
async function loadStats(){try{const r=await fetch('/stats.json');if(!r.ok)return;const j=await r.json();
statsEl.textContent='Stream-Zuschauer: '+j.stream_active+' aktiv / '+j.stream_total+' gesamt | HTTP-Verbindungen: '+(j.clients_active-j.stream_active)+' aktiv / '+j.clients_total+' gesamt | langsam getrennt: '+j.clients_slow+' | gesendet: '+(j.bytes_sent/1048576).toFixed(1)+' MiB | verworfen: '+(j.bytes_discarded/1048576).toFixed(1)+' MiB';}catch(e){}}
setInterval(loadStats,2000);loadStats();
function draw(){requestAnimationFrame(draw);cx.fillStyle='#000';cx.fillRect(0,0,cv.width,cv.height);
if(!analyser||!running)return;const d=new Uint8Array(analyser.fftSize);analyser.getByteTimeDomainData(d);
cx.strokeStyle='#0f0';cx.lineWidth=2;cx.beginPath();
for(let i=0;i<d.length;i++){const x=i/d.length*cv.width,y=d[i]/255*cv.height;i?cx.lineTo(x,y):cx.moveTo(x,y)}cx.stroke();}
draw();
function onaudio(e){const out=e.outputBuffer,F=out.length,L=out.getChannelData(0),R=out.getChannelData(1);
let off=0;while(off<F&&bufQ.length){const c=bufQ[0];const cf=c.length>>1;const take=Math.min(cf,F-off);
for(let i=0;i<take;i++){L[off+i]=c[i<<1];R[off+i]=c[(i<<1)|1]}
off+=take;if(take>=cf)bufQ.shift();else bufQ[0]=c.slice(take<<1)}
while(off<F){L[off]=0;R[off]=0;off++}}
function stop(){running=false;btn.innerHTML='&#9654; Play';
if(sp){try{sp.disconnect();sp.onaudioprocess=null}catch(e){}sp=null}
if(analyser){try{analyser.disconnect()}catch(e){}analyser=null}
if(ac){try{ac.close()}catch(e){}ac=null}bufQ=[];setStat('gestoppt');}
async function start(){
if(running){stop();return}
const AC=window.AudioContext||window.webkitAudioContext;
try{try{ac=new AC({sampleRate:44100})}catch(_){ac=new AC()}
if(ac.state==='suspended'){try{await ac.resume()}catch(_){}}
const headers={};if(authHeader)headers['Authorization']=authHeader;
const res=await fetch('/stream.wav',{headers});
if(res.status===401){const u=prompt('Passwort? (Username egal)');if(u===null){stop();return}
authHeader='Basic '+btoa(':'+u);bufQ=[];return start()}
if(!res.ok||!res.body){setStat('Fehler: HTTP '+res.status);stop();return}
analyser=ac.createAnalyser();analyser.fftSize=2048;
sp=ac.createScriptProcessor(4096,2,2);sp.onaudioprocess=onaudio;
sp.connect(analyser);analyser.connect(ac.destination);
running=true;btn.innerHTML='&#9632; Stop';setStat('verbunden — hoere zu');bufQ=[];
const reader=res.body.getReader();let headerSkipped=false;let leftover=new Uint8Array(0);
try{for(;;){const r=await reader.read();if(r.done)break;
const all=new Uint8Array(leftover.length+r.value.length);all.set(leftover);all.set(r.value,leftover.length);leftover=all;
if(!headerSkipped){if(leftover.length<44)continue;headerSkipped=true;leftover=leftover.slice(44)}
const usable=leftover.length-(leftover.length%4);const n=usable>>2;
if(n>0){const f=new Float32Array(n<<1);const dv=new DataView(leftover.buffer,leftover.byteOffset,usable);
for(let i=0;i<n;i++){f[i<<1]=dv.getInt16(i<<2,true)/32768;f[(i<<1)|1]=dv.getInt16((i<<2)+2,true)/32768}
bufQ.push(f);
if(bufQ.length>200)bufQ.splice(0,bufQ.length-200)}
leftover=leftover.slice(usable)}
}catch(e){}
if(running){setStat('Stream beendet — reconnect in 2 s');setTimeout(()=>{if(running){stop();start()}},2000)}
}catch(e){setStat('Fehler: '+e);stop()}}
btn.onclick=start;
</script></body></html>)WEBUI";

// Status-/Debug-Unterseite (/debug). Lädt /debug.json (vom status_provider
// der YAML-Lambda geliefert, kann beliebiges JSON sein) und /stats.json und
// rendert beides als verschachtelte Schlüssel-Wert-Tabellen. Auto-Refresh
// alle 2 s, abschaltbar.
static const char DEBUG_HTML[] = R"WEBUI(<!doctype html><html lang="de"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Status &amp; Debug — AirPlay Dual</title>
<style>
:root{color-scheme:dark}
body{font:14px/1.5 system-ui,sans-serif;background:#111;color:#ddd;margin:0;padding:1rem}
h1{font-size:1.2rem;margin:.2rem 0 .8rem}
nav{display:flex;gap:1rem;align-items:center;margin-bottom:1rem;flex-wrap:wrap}
a{color:#7ad}h2{font-size:1rem;color:#9cd;margin:1rem 0 .3rem}
table{border-collapse:collapse;width:100%;max-width:720px}
td{padding:.15rem .6rem .15rem 0;vertical-align:top}
td:first-child{color:#8ab;white-space:nowrap}
.err{color:#f88;white-space:pre-wrap}
#ts{color:#777;font-size:.8rem}
</style></head><body>
<h1>Status &amp; Debug</h1>
<nav>
<a href="/">&larr; Player</a>
<a href="/stats.json">stats.json</a>
<label><input type="checkbox" id="auto" checked> Auto (2 s)</label>
<button id="once">Jetzt aktualisieren</button>
<span id="ts"></span>
</nav>
<div id="out" class="err">Lade …</div>
<script>
const $=id=>document.getElementById(id);
const esc=s=>String(s).replace(/[&<>]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;'}[c]));
function render(v){
  if(v===null)return '<i>null</i>';
  if(typeof v==='boolean')return v?'<b style="color:#8e8">wahr</b>':'<b style="color:#e88">falsch</b>';
  if(typeof v==='number')return '<b>'+v+'</b>';
  if(typeof v==='object'){
    return '<table>'+Object.entries(v).map(([k,x])=>
      '<tr><td>'+esc(k)+'</td><td>'+render(x)+'</td></tr>').join('')+'</table>';
  }
  return esc(v);
}
async function grab(url){
  const r=await fetch(url,{cache:'no-store'});
  const t=await r.text();
  if(!r.ok)throw new Error(url+': HTTP '+r.status+' '+t.slice(0,120));
  try{return JSON.parse(t)}catch(e){return {'(roher Text)':t}}
}
async function refresh(){
  const parts=[];const errs=[];
  const jobs=[['status_provider (\u00a7 debug.json)','/debug.json'],['http_audio_stream (stats.json)','/stats.json']];
  for(const [name,url] of jobs){
    try{parts.push('<h2>'+esc(name)+'</h2>'+render(await grab(url)));}catch(e){errs.push(e.message)}
  }
  if(errs.length)$('out').innerHTML='<p class="err">'+esc(errs.join('\n'))+'</p>'+parts.join('');
  else $('out').innerHTML=parts.join('');
  $('ts').textContent=new Date().toLocaleTimeString();
}
let timer=null;
function setAuto(on){if(timer){clearInterval(timer);timer=null}if(on)timer=setInterval(refresh,2000)}
$('auto').onchange=e=>setAuto(e.target.checked);
$('once').onclick=refresh;
setAuto(true);refresh();
</script></body></html>)WEBUI";

void HttpAudioStreamSpeaker::client_task_body_(int fd) {
  struct timeval rto{
      .tv_sec = (int)(HEADER_READ_TIMEOUT_MS / 1000),
      .tv_usec = (int)((HEADER_READ_TIMEOUT_MS % 1000) * 1000),
  };
  struct timeval sto{
      .tv_sec = (int)(SEND_TIMEOUT_MS / 1000),
      .tv_usec = (int)((SEND_TIMEOUT_MS % 1000) * 1000),
  };
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rto, sizeof(rto));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sto, sizeof(sto));

  // TCP-Keepalive: erkennt stumm verstorbene Peers (WLAN weg, kein FIN),
  // damit der Client-Slot spaetestens nach ~25 s zurueckgegeben wird.
  // (FIN/RST faellt im Idle-Zweig ohnehin sofort auf — s.o.)
  const int ka_on = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &ka_on, sizeof(ka_on));
#ifdef TCP_KEEPIDLE
  int ka_idle = 10, ka_intvl = 5, ka_cnt = 3;
  ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &ka_idle, sizeof(ka_idle));
  ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &ka_intvl, sizeof(ka_intvl));
  ::setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &ka_cnt, sizeof(ka_cnt));
#endif

  auto client_done = [this, fd]() {
    this->clients_active_.fetch_sub(1);
    ::close(fd);
    ESP_LOGI(TAG, "Client getrennt (aktiv: %u)", this->clients_active_.load());
  };

  // 1) Request-Header lesen bis \r\n\r\n
  std::string req;
  char buf[512];
  bool headers_done = false;
  while (req.size() < MAX_REQUEST_BYTES) {
    const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) {
      client_done();
      return;
    }
    req.append(buf, (size_t)n);
    if (req.find("\r\n\r\n") != std::string::npos) {
      headers_done = true;
      break;
    }
  }
  if (!headers_done) {
    client_done();
    return;
  }

  // 2) Request-Line parsen: "METHOD PATH HTTP/x"
  const size_t line_end = req.find("\r\n");
  const std::string head_part = req.substr(0, line_end == std::string::npos ? req.size() : line_end);
  std::string method, path;
  {
    const size_t s1 = head_part.find(' ');
    if (s1 == std::string::npos) {
      method = "?";
    } else {
      method = head_part.substr(0, s1);
      const size_t s2 = head_part.find(' ', s1 + 1);
      path = head_part.substr(s1 + 1, (s2 == std::string::npos ? head_part.size() : s2) - s1 - 1);
    }
  }
  const size_t q = path.find('?');
  if (q != std::string::npos) path = path.substr(0, q);

  // Mini-Web-UI: "/" und "/index.html" => Player-Seite; "/stats.json" => Statistik.
  if (path == "/" || path == "/index.html") {
    std::string page = "HTTP/1.1 200 OK\r\n"
                       "Content-Type: text/html; charset=utf-8\r\n"
                       "Cache-Control: no-cache\r\n"
                       "Connection: close\r\n\r\n";
    page.append(INDEX_HTML);
    send_all(fd, page.data(), page.size());
    client_done();
    return;
  }
  if (path == "/stats.json") {
    char json[384];
    const int jn = snprintf(
        json, sizeof(json),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/json\r\n"
        "Cache-Control: no-cache\r\n"
        "Connection: close\r\n\r\n"
        "{\"clients_active\":%u,\"clients_total\":%" PRIu64 ",\"stream_active\":%u,\"stream_total\":%" PRIu64
        ",\"clients_slow\":%" PRIu64
        ",\"bytes_sent\":%" PRIu64 ",\"bytes_discarded\":%" PRIu64 "}",
        (unsigned)this->clients_active_.load(), this->clients_total_.load(),
        (unsigned)this->stream_active_.load(), this->stream_total_.load(),
        this->clients_slow_.load(), this->bytes_sent_.load(), this->bytes_discarded_.load());
    send_all(fd, json, (size_t)jn);
    client_done();
    return;
  }
  // Status-/Debug-Unterseite: /debug = HTML mit Auto-Refresh; /debug.json =
  // Rohoutput des status_provider_ (YAML-Lambda). Ohne Provider: 501.
  if (path == "/debug") {
    std::string page = "HTTP/1.1 200 OK\r\n"
                       "Content-Type: text/html; charset=utf-8\r\n"
                       "Cache-Control: no-cache\r\n"
                       "Connection: close\r\n\r\n";
    page.append(DEBUG_HTML);
    send_all(fd, page.data(), page.size());
    client_done();
    return;
  }
  if (path == "/debug.json") {
    std::string resp;
    if (this->status_provider_) {
      // HINWEIS: ESP-IDF wird mit -fno-exceptions gebaut -> kein try/catch
      // möglich. Wirft das Provider-Lambda eine Ausnahme, endet die Task-
      // schleife im Abbruch — das Lambda darf also nie werfen (nur
      // threadsichere Accessor: Atomics, ESP-IDF-C-APIs).
      std::string body = this->status_provider_();
      if (body.empty()) body = "{}";
      resp = "HTTP/1.1 200 OK\r\n"
             "Content-Type: application/json\r\n"
             "Cache-Control: no-cache\r\n"
             "Connection: close\r\n\r\n";
      resp += body;
    } else {
      resp = "HTTP/1.1 501 Not Implemented\r\n"
             "Content-Type: application/json\r\n"
             "Cache-Control: no-cache\r\n"
             "Connection: close\r\n\r\n"
             R"({"error":"kein status_provider konfiguriert"})";
    }
    send_all(fd, resp.data(), resp.size());
    client_done();
    return;
  }

  auto send_simple = [&fd](const char *status, const char *ctype, const char *extra) {
    std::string resp(status);
    resp += "\r\nContent-Type: ";
    resp += ctype;
    resp += "\r\n";
    if (extra) {
      resp += extra;
      resp += "\r\n";
    }
    resp += "Connection: close\r\n\r\n";
    send_all(fd, resp.data(), resp.size());
  };

  if (path != this->mount_) {
    send_simple("HTTP/1.1 404 Not Found", "text/plain", nullptr);
    client_done();
    return;
  }
  if (!this->password_.empty()) {
    std::string auth;
    if (!header_contains(req, "Authorization", auth) || auth.rfind("Basic ", 0) != 0) {
      send_simple("HTTP/1.1 401 Unauthorized", "text/plain", "WWW-Authenticate: Basic realm=\"airplay\"");
      client_done();
      return;
    }
    std::string decoded;
    base64_decode(auth.substr(6), decoded);
    const size_t colon = decoded.rfind(':');
    if (colon == std::string::npos || decoded.substr(colon + 1) != this->password_) {
      send_simple("HTTP/1.1 403 Forbidden", "text/plain", nullptr);
      client_done();
      return;
    }
  }
  if (method == "HEAD") {
    send_simple("HTTP/1.1 200 OK", "audio/wav", nullptr);
    client_done();
    return;
  }
  if (method != "GET" && method != "PLAY") {  // PLAY: Manche Shoutcast-Clients senden das
    send_simple("HTTP/1.1 405 Method Not Allowed", "text/plain", nullptr);
    client_done();
    return;
  }

  // 3) 200 OK + Chunked-Header
  {
    std::string resp =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: audio/wav\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Cache-Control: no-cache\r\n"
        "Ice-Public: 1\r\n"
        "Server: esphome-http_audio_stream\r\n"
        "Connection: keep-alive\r\n\r\n";
    if (send_all(fd, resp.data(), resp.size()) < 0) {
      client_done();
      return;
    }
  }

  // WAV-Kopf (44 B) als erster Chunk; Datengröße 0xFFFFFFFF = Streaming.
  {
    uint8_t h[44] = {};
    const uint32_t rate = this->stream_info_.get_sample_rate();
    const uint32_t ch = this->stream_info_.get_channels();
    const uint32_t bits = this->stream_info_.get_bits_per_sample();
    const uint32_t align = ch * bits / 8;
    const uint32_t byte_rate = rate * align;
    const uint32_t riff_size = 0xFFFFFFFFu;
    const uint32_t fmt_size = 16;
    const uint32_t data_size = 0xFFFFFFFFu;
    memcpy(h, "RIFF", 4);
    h[4] = riff_size & 0xFF;
    h[5] = (riff_size >> 8) & 0xFF;
    h[6] = (riff_size >> 16) & 0xFF;
    h[7] = (riff_size >> 24) & 0xFF;
    memcpy(h + 8, "WAVE", 4);
    memcpy(h + 12, "fmt ", 4);
    h[16] = fmt_size & 0xFF;
    h[17] = (fmt_size >> 8) & 0xFF;
    h[18] = (fmt_size >> 16) & 0xFF;
    h[19] = (fmt_size >> 24) & 0xFF;
    const uint16_t pcm = 1;
    h[20] = pcm & 0xFF;
    h[21] = (pcm >> 8) & 0xFF;
    h[22] = ch & 0xFF;
    h[23] = (ch >> 8) & 0xFF;
    h[24] = rate & 0xFF;
    h[25] = (rate >> 8) & 0xFF;
    h[26] = (rate >> 16) & 0xFF;
    h[27] = (rate >> 24) & 0xFF;
    h[28] = byte_rate & 0xFF;
    h[29] = (byte_rate >> 8) & 0xFF;
    h[30] = (byte_rate >> 16) & 0xFF;
    h[31] = (byte_rate >> 24) & 0xFF;
    h[32] = align & 0xFF;
    h[33] = (align >> 8) & 0xFF;
    h[34] = bits & 0xFF;
    h[35] = (bits >> 8) & 0xFF;
    memcpy(h + 36, "data", 4);
    h[40] = data_size & 0xFF;
    h[41] = (data_size >> 8) & 0xFF;
    h[42] = (data_size >> 16) & 0xFF;
    h[43] = (data_size >> 24) & 0xFF;
    char chunk_hdr[32];
    const int hn = snprintf(chunk_hdr, sizeof(chunk_hdr), "%x\r\n", 44u);
    if (send_all(fd, chunk_hdr, (size_t)hn) < 0 || send_all(fd, h, 44) < 0 || send_all(fd, "\r\n", 2) < 0) {
      client_done();
      return;
    }
  }

  // 4) Streaming-Schleife
  auto client_state = this->register_client_();
  // Echte Audio-Zuschauer-Verbindung (Mount-Pfad) — getrennt von reinen
  // HTTP-Verbindungen (Status-Polls, Seiten) zaehlen. 1:1 zum finalen
  // unregister_client_()/stream_active_-- am Ende dieser Funktion: alle
  // frühen Abbruchpfade liegen VOR diesem Punkt.
  this->stream_active_.fetch_add(1);
  this->stream_total_.fetch_add(1);
  ESP_LOGI(TAG, "Stream-Zuschauer verbunden (aktiv: %u, gesamt: %llu)",
           (unsigned)this->stream_active_.load(), (unsigned long long)this->stream_total_.load());
  bool stream_ok = true;
  std::vector<uint8_t> chunk;
  chunk.reserve(CHUNK_BYTES + 64);
  while (stream_ok) {
    size_t avail = 0;
    {
      std::lock_guard<std::mutex> lock(this->ring_mutex_);
      const uint64_t head = this->head_.load(std::memory_order_relaxed);
      uint64_t cursor = client_state->cursor.load(std::memory_order_relaxed);
      if (head - cursor > this->ring_capacity_) {
        // Client zu langsam — trennen statt den Producer dauerhaft zu blocken.
        ESP_LOGW(TAG, "Client zu langsam (>%" PRIu32 " B zurück), getrennt", this->ring_capacity_);
        this->clients_slow_.fetch_add(1);
        break;
      }
      avail = (size_t)(head - cursor);
    }
    if (avail == 0) {
      // LECK-FIX (Client-Slots): Steht hier keine Audio an, wuerde der Task
      // sonst ewig im vTaskDelay-Loop hangen — er merkt NICHT, wenn der
      // Client stumm verschwindet (Tab geschlossen, Sleep, WLAN weg). Dann
      // bleibt clients_active dauerhaft zu hoch; nach max_clients Versuchen
      // ist der Server fuer alle unerreichbar (Counter >= Max -> ablehnen).
      // Deshalb: nicht-blockierender Probe-Lescheck auf FIN(0)/RST(-1).
      char probe[8];
      const ssize_t pr = ::recv(fd, probe, sizeof(probe), MSG_DONTWAIT);
      if (pr == 0) {
        ESP_LOGI(TAG, "Stream-Client geschlossen (FIN, idle) — Slot zurueckgegeben");
        break;
      }
      if (pr < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        ESP_LOGI(TAG, "Stream-Client Fehler (idle, errno %d) — Slot zurueckgegeben", errno);
        break;
      }
      vTaskDelay(pdMS_TO_TICKS(2));
      continue;
    }
    const size_t n = std::min<size_t>(avail, CHUNK_BYTES);
    chunk.clear();
    char hdr[32];
    const int hn = snprintf(hdr, sizeof(hdr), "%x\r\n", (unsigned)n);
    chunk.insert(chunk.end(), hdr, hdr + hn);
    {
      std::lock_guard<std::mutex> lock(this->ring_mutex_);
      const uint64_t head = this->head_.load(std::memory_order_relaxed);
      const uint64_t cursor = client_state->cursor.load(std::memory_order_relaxed);
      size_t take = std::min<size_t>(n, (size_t)(head - cursor));
      if (take == 0) continue;  // neuer Stand unter dem Lock
      // Wrap-aware kopieren
      size_t off = 0;
      while (off < take) {
        const uint64_t pos = (cursor + off) & (this->ring_capacity_ - 1);
        const size_t c = std::min<size_t>(take - off, this->ring_capacity_ - pos);
        chunk.insert(chunk.end(), this->ring_.data() + pos, this->ring_.data() + pos + c);
        off += c;
      }
      client_state->cursor = cursor + take;
    }
    chunk.insert(chunk.end(), '\r');
    chunk.insert(chunk.end(), '\n');
    this->bytes_sent_.fetch_add(n, std::memory_order_relaxed);
    if (send_all(fd, chunk.data(), chunk.size()) < 0) break;  // Timeout/Abbruch
  }

  this->unregister_client_(client_state);
  this->stream_active_.fetch_sub(1);
  ESP_LOGI(TAG, "Stream-Zuschauer getrennt (aktiv: %u)", (unsigned)this->stream_active_.load());
  client_done();
}

}  // namespace esphome::http_audio_stream