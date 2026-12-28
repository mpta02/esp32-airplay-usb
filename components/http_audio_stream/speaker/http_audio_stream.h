#pragma once

// http_audio_stream — Gateway-Ausgabe für ESPHome auf dem ESP32-S3.
//
// Nimmt den Audio-Stream aus einer Media-Pipeline (z.B. AirPlay-Empfang)
// entgegen und liefert ihn als HTTP-Audio-Stream (Icecast/Internetradio-artig,
// WAV/PCM16 in HTTP-Chunks) an alle Geräte im LAN.
//
// Architektur:
//   - Ein Byte-Ringpuffer (Produzent = play() der Pipeline, Konsumenten =
//     eine Thread/Task pro HTTP-Client).
//   - Ein Accept-Task lauscht auf einem TCP-Port; pro Client ein Task mit
//     eigenem Lesecursor.
//   - Rückstoss (Backpressure): play() blockiert höchstens `write_timeout`
//     ms, wenn der Ringpuffer voll ist; ohne Clients wird verworfen, damit
//     die AirPlay-Pipeline nie steht.

#include "esphome/components/audio/audio.h"
#include "esphome/components/speaker/speaker.h"
#include "esphome/core/component.h"

// ESP-IDF-Header für das optionale `status_provider`-Lambda in der YAML
// (esp_get_free_heap_size, esp_wifi_sta_get_ap_info). Diese Header landen über
// das generierte esphome.h AUCH im Hauptprogramm (main.cpp) — dort stehen sie
// den YAML-Lambdas zur Verfügung. Ein `#include` direkt in einer YAML-Lambda
// bleibt im Funktionskörper und ist dort für extern-"C"-Header illegal!
#include <esp_system.h>
#include <esp_wifi.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace esphome::http_audio_stream {

class HttpAudioStreamSpeaker : public speaker::Speaker, public Component {
 public:
  HttpAudioStreamSpeaker() = default;

  void setup() override;
  void loop() override;
  void dump_config() override;

  // WICHTIG: muss NIEDRIGER als der Netzwerk-Component (AFTER_BLUETOOTH=300)
  // sein, sonst läuft setup() VOR esp_netif_init()/lwIP-Init und der erste
  // socket()-Aufruf im server_task_ triggert einen FreeRTOS-Assert (Boot-Loop).
  // Siehe PRUEFBERICHT F4. Dieselbe Lösung verwendet die AirPlay-Component.
  float get_setup_priority() const override { return setup_priority::LATE; }

  // speaker::Speaker
  size_t play(const uint8_t *data, size_t length, TickType_t ticks_to_wait) override;
  size_t play(const uint8_t *data, size_t length) override;
  bool has_buffered_data() const override;
  void start() override;
  void stop() override;
  void finish() override;
  void drain() override;

  // Konfiguration (vom Python-Code aufgerufen)
  void set_stream_info(const audio::AudioStreamInfo &info) { this->stream_info_ = info; }
  void set_port(uint16_t port) { this->port_ = port; }
  void set_max_clients(uint8_t max_clients) { this->max_clients_ = max_clients; }
  void set_mount(std::string mount) { this->mount_ = std::move(mount); }
  void set_ring_size(uint32_t size) { this->ring_size_request_ = size; }
  void set_stream_password(std::string password) { this->password_ = std::move(password); }

  // Öffentlicher Zugriff für Template-Sensoren (Sichtbarkeit "wer hoert zu").
  // Zwei getrennte zaehler-Ebenen (Anfrage Nutzer 2026-12-28: "man soll beides
  // erkennen — HTTP-Verbindungen UND Stream-Verbindungen"):
  //   clients_active_/clients_total_  = ALLE offenen/akkzeptierten TCP-Verbindungen
  //                                     (auch kurze Status-Polls der Web-Seite)
  //   stream_active_/stream_total_    = nur echte Audio-Zuschauer (Mount-Pfad,
  //                                     d.h. /stream.wav bzw. was mount_ ist)
  // "HTTP allein" = clients_active - stream_active (rechnet die UI/Doku vor).
  uint32_t get_active_clients() const { return this->clients_active_.load(); }
  uint64_t get_total_clients() const { return this->clients_total_.load(); }
  uint32_t get_stream_active() const { return this->stream_active_.load(); }
  uint64_t get_stream_total() const { return this->stream_total_.load(); }

  /// Optionaler Status/Debug-Provider (YAML-Lambda -> std::function<std::string()>).
  /// Wird auf dem HTTP-Client-Task aufgerufen, wenn /debug.json angefragt wird;
  /// sollte einen JSON-String liefern. Darf aus diesem Task heraus nur
  /// threadsichere Accessor lesen (Atomics, ESP-IDF-APIs).
  void set_status_provider(std::function<std::string()> provider) {
    this->status_provider_ = std::move(provider);
  }

 protected:
  bool has_unplayed_audio() const override;

  // --- Ringpuffer -----------------------------------------------------
  // Capacity ist eine Zweierpotenz; head_ ist ein monotoner Zähler der
  // produzierten Bytes. Jeder Client hat einen eigenen Cursor in clients_.
  struct ClientState {
    std::atomic<uint64_t> cursor{0};
  };
  bool ensure_ring_();
  size_t ring_write_(const uint8_t *data, size_t length, uint32_t timeout_ms);
  std::shared_ptr<ClientState> register_client_();
  void unregister_client_(const std::shared_ptr<ClientState> &client);

  // --- HTTP-Server ----------------------------------------------------
  void server_task_();
  void client_task_body_(int fd);
  size_t play_internal(const uint8_t *data, size_t length, uint32_t timeout_ms);

  // --- Statistik -------------------------------------------------------
  std::atomic<uint32_t> clients_active_{0};
  std::atomic<uint64_t> clients_total_{0};
  // Nur echte Audio-Stream-Verbindungen (Mount-Pfad); 1:1 zu
  // register_client_()/unregister_client_() in client_task_body_ gepflegt.
  std::atomic<uint32_t> stream_active_{0};
  std::atomic<uint64_t> stream_total_{0};
  std::atomic<uint64_t> clients_slow_{0};
  std::atomic<uint64_t> bytes_sent_{0};
  std::atomic<uint64_t> bytes_discarded_{0};
  uint32_t last_stats_ms_{0};

  // --- Konfiguration ----------------------------------------------------
  std::function<std::string()> status_provider_;
  audio::AudioStreamInfo stream_info_{16, 2, 44100};
  uint16_t port_{8080};
  uint8_t max_clients_{4};
  std::string mount_ = "/stream.wav";
  std::string password_;
  uint32_t ring_size_request_{65536};

  // --- Ringpuffer -------------------------------------------------------
  std::vector<uint8_t> ring_;
  uint32_t ring_capacity_{0};  // Zweierpotenz
  std::atomic<uint64_t> head_{0};
  mutable std::mutex ring_mutex_;
  std::condition_variable ring_cv_;
  // Aktive Clients; protected by ring_mutex_.
  std::vector<std::shared_ptr<ClientState>> clients_;
  std::atomic<bool> server_running_{false};
  std::atomic<bool> format_error_logged_{false};
};

}  // namespace esphome::http_audio_stream