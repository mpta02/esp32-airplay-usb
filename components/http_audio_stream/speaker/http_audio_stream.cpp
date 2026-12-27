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
// Case-insentliches Nachschlagen eines Header-Werts; headers darf die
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
  // (stream limits sind fixiert);Mismatch nur als Fallback loggen.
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
    // Fortschritt an die Media-Pipeline melden ( like usb_audio/i2s).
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
        ESP_LOGW(TAG, "accept() fehlgeschlagen (errno %d)", errno);
        accept_failed = true;
        break;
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
  if (method != "GET" && method != "PLAY") {  // PLAY: Some Shoutcast-Clients senden das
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
        ESP_LOGW(TAG, "Client zu langsam (> %" PRIu32 " B zurück), getrennt", this->ring_capacity_);
        this->clients_slow_.fetch_add(1);
        break;
      }
      avail = (size_t)(head - cursor);
    }
    if (avail == 0) {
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
      uint64_t cursor = client_state->cursor.load(std::memory_order_relaxed);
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
  client_done();
}

}  // namespace esphome::http_audio_stream