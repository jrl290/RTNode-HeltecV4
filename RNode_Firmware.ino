// Copyright (C) 2024, Mark Qvist

// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.

// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.

// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.

// CBA Reticulum includes must come before local to avoid collision with local defines
#ifdef HAS_RNS
#include <Transport.h>
#include <Reticulum.h>
#include <Interface.h>
#include <Log.h>
#include <Bytes.h>
#include <queue>
#endif

#include <Arduino.h>
#include <SPI.h>
#include "Utilities.h"

// CBA Firewall Mode
// NOTE: FIREWALL_MODE is the compile flag for Firewall Mode.
// This is the only operating mode in this fork.
// temporarily as a compatibility shim during cleanup.
#ifdef FIREWALL_MODE
#include "FirewallMode.h"
#include "TcpInterface.h"
#include "FirewallConfig.h"
#include "Advertise.h"
#include "BleInterface.h"
#include "MdnsService.h"
#include "EthernetUsb.h"
#include "esp_bt.h"
#include <StampExchange.h>
#endif
#include "ResourceMonitor.h"

// CBA FileSystem
#if defined(RNS_USE_FS)
#include "FileSystem.h"
#else
#include "NoopFileSystem.h"
#endif

// CBA SD
#if HAS_SDCARD
#include <SD.h>
SPIClass SDSPI(HSPI);
#endif

#if MCU_VARIANT == MCU_ESP32
  #include <esp_task_wdt.h>
  #include <esp_heap_caps.h>
#endif

// ── Forward declarations ──────────────────────────────────────────
// The Arduino preprocessor normally generates these from the .ino,
// but PlatformIO 6.1.18's preprocessor occasionally fails to emit
// prototypes for functions defined later in the file.  Explicit
// declarations here ensure the sketch compiles regardless of
// toolchain version.
void serial_interrupt_init();
void serial_poll();
void buffer_serial();
#ifdef FIREWALL_MODE
void stamp_exchange_setup_poll();
#endif
bool medium_free();
void update_radio_lock();
void update_airtime();
void update_modem_status();
void validate_status();
void transmit(uint16_t size);
void flush_queue();
void pop_queue();

// WDT timeout
#define WDT_TIMEOUT 60  // seconds

FIFOBuffer serialFIFO;
uint8_t serialBuffer[CONFIG_UART_BUFFER_SIZE+1];

FIFOBuffer16 packet_starts;
uint16_t packet_starts_buf[CONFIG_QUEUE_MAX_LENGTH+1];

FIFOBuffer16 packet_lengths;
uint16_t packet_lengths_buf[CONFIG_QUEUE_MAX_LENGTH+1];

uint8_t packet_queue[CONFIG_QUEUE_SIZE];

volatile uint8_t queue_height = 0;
volatile uint16_t queued_bytes = 0;

// Proofs go ahead of the data waiting to go on the air (James, 2026-12-01,
// "Confirmations first"; RETICULUM_BEHAVIOUR.md §8). A proof answers a packet
// its sender is waiting on; one that waits behind data past the sender's wait
// makes the sender send again, on a channel that is already full. They wait in
// these few slots, which the radio takes from first, never ahead of a packet
// already on the air. They can't jump the data queue itself: its ring frees
// its oldest bytes first, so a packet can't leave it out of turn. queue_height
// counts them too.
static const uint8_t PROOF_QUEUE_MAX = 4;
// A packet proof with its signature, a link's proof with its key and
// signalling, with both headers and an IFAC: under 160 bytes.
static const uint16_t PROOF_MAX_LENGTH = 160;
static uint8_t proof_queue[PROOF_QUEUE_MAX][PROOF_MAX_LENGTH];
static uint16_t proof_lengths[PROOF_QUEUE_MAX];
static uint8_t proof_head = 0;
static uint8_t proof_count = 0;
volatile uint16_t queue_cursor = 0;
volatile uint16_t current_packet_start = 0;
volatile bool serial_buffering = false;
#if HAS_BLUETOOTH || HAS_BLE == true
  bool bt_init_ran = false;
#endif

#if HAS_CONSOLE
  #include "Console.h"
#endif

#if PLATFORM == PLATFORM_ESP32 || PLATFORM == PLATFORM_NRF52
  #define MODEM_QUEUE_SIZE 8
  typedef struct {
          size_t len;
          int rssi;
          int snr_raw;
          uint8_t data[];
  } modem_packet_t;
  static xQueueHandle modem_packet_queue = NULL;

  static modem_packet_t* modem_packet_alloc(size_t len) {
    size_t allocation_size = sizeof(modem_packet_t) + len;
    #if MCU_VARIANT == MCU_ESP32
      if (ESP.getPsramSize() > 0) {
        modem_packet_t *packet = (modem_packet_t*)heap_caps_malloc(allocation_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (packet) return packet;
      }
      return (modem_packet_t*)heap_caps_malloc(allocation_size, MALLOC_CAP_8BIT);
    #else
      return (modem_packet_t*)malloc(allocation_size);
    #endif
  }

  static void modem_packet_free(modem_packet_t *packet) {
    free(packet);
  }
#endif

char sbuf[128];

#if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
  bool packet_ready = false;
#endif

#if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
void update_csma_parameters();
#endif

#ifdef HAS_RNS
// CBA LoRa interface
class LoRaInterface : public RNS::InterfaceImpl {
public:
	LoRaInterface() : RNS::InterfaceImpl("LoRaInterface") {
		_IN = true;
		_OUT = true;
		_HW_MTU = 508;
		// Relayed announces use at most 2% of LoRa airtime
		// (RETICULUM_BEHAVIOUR.md §7). loop() keeps the bitrate in step.
		_announce_cap = RNS::Type::Reticulum::ANNOUNCE_CAP/100.0;
	}
	LoRaInterface(const char *name) : RNS::InterfaceImpl(name) {
		_IN = true;
		_OUT = true;
		_HW_MTU = 508;
		_announce_cap = RNS::Type::Reticulum::ANNOUNCE_CAP/100.0;
	}
	virtual ~LoRaInterface() {
		_name = "deleted";
	}
	// Transport reads the bitrate for link and receipt timeouts, path scores
	// and the announce cap; loop() keeps it in step with the radio.
	void bitrate(uint32_t bitrate) { _bitrate = bitrate; }
protected:
	virtual void handle_incoming(const RNS::Bytes& data) {
    VERBOSEF("[LoRa] RX %u bytes", data.size());
    TRACEF("LoRaInterface.handle_incoming: (%u bytes) data: %s", data.size(), data.toHex().c_str());
    TRACE("LoRaInterface.handle_incoming: sending packet to rns...");
    res::Timed res_rx(res::RX);
    InterfaceImpl::handle_incoming(data);
  }
	virtual void send_outgoing(const RNS::Bytes& data) {
    // CBA NOTE header will be addded later by transmit function
    VERBOSEF("[LoRa] TX %u bytes", data.size());
    TRACEF("LoRaInterface.send_outgoing: (%u bytes) data: %s", data.size(), data.toHex().c_str());
    TRACE("LoRaInterface.send_outgoing: adding packet to outgoing queue...");

    const size_t available_bytes = CONFIG_QUEUE_SIZE - queued_bytes;
    if (fifo16_isfull(&packet_starts) || fifo16_isfull(&packet_lengths) ||
        queue_height >= CONFIG_QUEUE_MAX_LENGTH || data.size() > available_bytes) {
        WARNINGF("[LoRa] TX DROP %u bytes: queue packets=%u bytes=%u",
            data.size(), queue_height, queued_bytes);
        res::note_lora_drop();
        return;
    }

    for (size_t i = 0; i < data.size(); i++) {
        queued_bytes++;
        packet_queue[queue_cursor++] = data.data()[i];
        if (queue_cursor == CONFIG_QUEUE_SIZE) queue_cursor = 0;
    }

    uint16_t packet_start = current_packet_start;
    uint16_t packet_length = data.size();
    if (packet_length >= MIN_L) {
        queue_height++;
        fifo16_push(&packet_starts, packet_start);
        fifo16_push(&packet_lengths, packet_length);
        current_packet_start = queue_cursor;
        res::note_lora_queued(queue_height);
    }
    // Perform post-send housekeeping
    InterfaceImpl::handle_outgoing(data);
  }
	// A proof (RETICULUM_BEHAVIOUR.md §8): into its own slots, which the radio
	// takes from first. One too long for a slot, or with every slot taken,
	// goes in its turn as before.
	virtual void send_outgoing_first(const RNS::Bytes& data) {
    if (data.size() < MIN_L || data.size() > PROOF_MAX_LENGTH || proof_count >= PROOF_QUEUE_MAX ||
        queue_height >= CONFIG_QUEUE_MAX_LENGTH) {
      send_outgoing(data);
      return;
    }
    uint8_t slot = (proof_head + proof_count) % PROOF_QUEUE_MAX;
    memcpy(proof_queue[slot], data.data(), data.size());
    proof_lengths[slot] = data.size();
    proof_count++;
    queue_height++;
    VERBOSEF("[LoRa] TX %u bytes, a proof, ahead of %u waiting", data.size(), (unsigned)(queue_height - proof_count));
    res::note_lora_queued(queue_height);
    InterfaceImpl::handle_outgoing(data);
  }
};

// CBA logger callback
void on_log(const char* msg, RNS::LogLevel level) {
/*
	Serial.print(RNS::getTimeString());
	Serial.print(" [");
	Serial.print(RNS::getLevelName(level));
	Serial.print("] ");
	Serial.println(msg);
	Serial.flush();
*/
  String line = RNS::getTimeString() + String(" [") + RNS::getLevelName(level) + "] " + msg + "\n";
	Serial.print(line);
	Serial.flush();
#ifdef FIREWALL_MODE
	// While the USB port is an Ethernet adapter's host, USB serial is gone.
	ethernet_usb::mirror_log(line);
#endif

#ifdef HAS_SDCARD
	File file = SD.open("/logfile.txt", FILE_APPEND);
	if (file) {
    file.write((uint8_t*)line.c_str(), line.length());
    file.close();
  }
#endif  // HAS_SDCARD
}

// CBA receive packet callback
void on_receive_packet(const RNS::Bytes& raw, const RNS::Interface& interface) {
#ifdef HAS_SDCARD
  TRACE("Logging receive packet to SD");
  String line = RNS::getTimeString() + String(" recv: ") + String(raw.toHex().c_str()) + "\n";
	File file = SD.open("/tracefile.txt", FILE_APPEND);
	if (file) {
    file.write((uint8_t*)line.c_str(), line.length());
    file.close();
  }
	RNS::Packet packet({RNS::Type::NONE}, raw);
	if (packet.unpack()) {
    String line = RNS::getTimeString() + String(" recv: ") + String(packet.dumpString().c_str()) + "\n";
    File file = SD.open("/tracedetails.txt", FILE_APPEND);
    if (file) {
      file.write((uint8_t*)line.c_str(), line.length());
      file.close();
    }
	}
#endif  // HAS_SDCARD
}

// CBA transmit packet callback
void on_transmit_packet(const RNS::Bytes& raw, const RNS::Interface& interface) {
#ifdef HAS_SDCARD
  TRACE("Logging transmit packet to SD");
  String line = RNS::getTimeString() + String(" send: ") + String(raw.toHex().c_str()) + "\n";
	File file = SD.open("/tracefile.txt", FILE_APPEND);
	if (file) {
    file.write((uint8_t*)line.c_str(), line.length());
    file.close();
  }
	RNS::Packet packet({RNS::Type::NONE}, raw);
	if (packet.unpack()) {
    String line = RNS::getTimeString() + String(" send: ") + String(packet.dumpString().c_str()) + "\n";
    File file = SD.open("/tracedetails.txt", FILE_APPEND);
    if (file) {
      file.write((uint8_t*)line.c_str(), line.length());
      file.close();
    }
	}
#endif  // HAS_SDCARD
}

// CBA RNS
RNS::Reticulum reticulum(RNS::Type::NONE);
RNS::Interface lora_interface(RNS::Type::NONE);
LoRaInterface* lora_interface_impl = nullptr;
RNS::FileSystem filesystem(RNS::Type::NONE);

#ifdef FIREWALL_MODE
// Firewall mode: TCP backbone interface + state
FirewallState firewall_state = {};
// rnprobe responder switch from the saved settings, handed to Reticulum
// before it starts (default off).
bool firewall_probe_enabled = false;
RNS::Interface tcp_rns_interfaces[FIREWALL_BACKBONE_SLOTS] = {
  RNS::Interface(RNS::Type::NONE),
  RNS::Interface(RNS::Type::NONE),
  RNS::Interface(RNS::Type::NONE),
  RNS::Interface(RNS::Type::NONE)
};
TcpInterface*  tcp_interface_ptrs[FIREWALL_BACKBONE_SLOTS] = { nullptr, nullptr, nullptr, nullptr };
// Local TCP server
RNS::Interface local_tcp_rns_interface(RNS::Type::NONE);
TcpInterface*  local_tcp_interface_ptr = nullptr;
// RTC memory flag — survives software reset but not power cycle
RTC_NOINIT_ATTR uint32_t firewall_config_request;
#define FIREWALL_CONFIG_MAGIC 0xC0F19A7E
// RTC flag to skip config portal on next boot (set when user powers off from WCC)
RTC_NOINIT_ATTR uint32_t firewall_skip_config;
#define FIREWALL_SKIP_MAGIC 0x5E1FC0F0

// Bootloop detection: count rapid reboots in RTC memory.
// After BOOTLOOP_THRESHOLD consecutive reboots within BOOTLOOP_WINDOW_MS,
// force entry into the config portal so the user can fix settings.
#define BOOTLOOP_THRESHOLD   5
#define BOOTLOOP_WINDOW_MS   120000   // 2 minutes
#define BOOTLOOP_MAGIC       0xB007100D
RTC_NOINIT_ATTR uint32_t bootloop_magic;
RTC_NOINIT_ATTR uint32_t bootloop_count;
RTC_NOINIT_ATTR uint32_t bootloop_first_boot_ms;

// Node public hash — cached in RTC so the config portal can display it without
// needing to start RNS.  Populated after the transport destination is created
// on a normal boot; survives software reboots into the captive portal.
// "PKHB" since v1.0.55, when the probe address grew from 20 characters to all
// 32: a board updated without a power cut shows "after first normal boot"
// until it has booted normally, never the old cut value. FirewallConfig.h has
// the same value.
#define NODE_HASH_RTC_MAGIC  0x504B4842UL  // "PKHB"
RTC_NOINIT_ATTR uint32_t rtc_node_hash_magic;
RTC_NOINIT_ATTR char     rtc_node_hash_hex[33];  // 32 hex chars + NUL
RTC_NOINIT_ATTR char     rtc_probe_hash_hex[33]; // 32 hex chars + NUL (issue #53)

RTC_NOINIT_ATTR ResetReport reset_report;

static uint16_t nominal_path_table_maxsize = 0;
static uint16_t nominal_path_table_maxpersist = 0;

bool reset_report_available() {
  return reset_report.magic == RESET_REPORT_MAGIC
      && reset_report.version == RESET_REPORT_VERSION
      && reset_report.cause != RESET_CAUSE_NONE;
}

const char* reset_cause_label(uint8_t cause) {
  switch (cause) {
    case RESET_CAUSE_HEAP_WATCHDOG: return "Heap watchdog";
    case RESET_CAUSE_WIFI_WATCHDOG: return "WiFi watchdog";
    default: return "Unknown";
  }
}

const char* heap_stage_label(uint8_t stage) {
  switch (stage) {
    case HEAP_STAGE_SHED: return "Queue shedding";
    case HEAP_STAGE_TRIM: return "Path-table trim";
    default: return "None";
  }
}

const char* reset_reason_label(uint8_t reason) {
  switch (reason) {
    case 0: return "Pending";
    case POWERON_RESET: return "Power-on";
    case RTC_SW_SYS_RESET: return "Software reset";
    case DEEPSLEEP_RESET: return "Deep sleep wake";
    case TG0WDT_SYS_RESET: return "Timer group 0 watchdog";
    case TG1WDT_SYS_RESET: return "Timer group 1 watchdog";
    case RTCWDT_SYS_RESET: return "RTC watchdog";
    case INTRUSION_RESET: return "Brownout/intrusion";
    case TG0WDT_CPU_RESET: return "CPU watchdog (TG0)";
    case TG1WDT_CPU_RESET: return "CPU watchdog (TG1)";
    case RTC_SW_CPU_RESET: return "CPU software reset";
    case RTCWDT_CPU_RESET: return "RTC CPU watchdog";
    case RTCWDT_BROWN_OUT_RESET: return "Brownout";
    case RTCWDT_RTC_RESET: return "RTC reset";
    case SUPER_WDT_RESET: return "Super watchdog";
    case GLITCH_RTC_RESET: return "Clock glitch";
    case EFUSE_RESET: return "eFuse CRC";
    case USB_UART_CHIP_RESET: return "USB UART reset";
    case USB_JTAG_CHIP_RESET: return "USB JTAG reset";
    case POWER_GLITCH_RESET: return "Power glitch";
    default: return "Other";
  }
}

static void clear_reset_report() {
  memset(&reset_report, 0, sizeof(reset_report));
}

static void note_reset_report_boot_reason() {
  uint8_t reset_reason = (uint8_t)rtc_get_reset_reason(0);

  if (reset_reason == POWERON_RESET) {
    clear_reset_report();
    return;
  }

  if (reset_report_available() && reset_report.observed_reset_reason == 0) {
    reset_report.observed_reset_reason = reset_reason;
    Serial.printf("[RTNode] Last automatic reset: %s, observed=%s, heap=%lu, min=%lu, max_alloc=%lu\r\n",
                  reset_cause_label(reset_report.cause),
                  reset_reason_label(reset_report.observed_reset_reason),
                  reset_report.free_heap,
                  reset_report.min_free_heap,
                  reset_report.max_alloc_heap);
  }
}

static void capture_reset_report(uint8_t cause, uint8_t heap_stage, uint32_t free_heap, int32_t wifi_status) {
  reset_report.magic = RESET_REPORT_MAGIC;
  reset_report.version = RESET_REPORT_VERSION;
  reset_report.cause = cause;
  reset_report.heap_stage = heap_stage;
  reset_report.observed_reset_reason = 0;
  reset_report.uptime_ms = millis();
  reset_report.free_heap = free_heap;
  reset_report.min_free_heap = ESP.getMinFreeHeap();
  reset_report.max_alloc_heap = ESP.getMaxAllocHeap();
  reset_report.wifi_status = wifi_status;
  reset_report.path_table_maxsize = RNS::Transport::path_table_maxsize();
  reset_report.path_table_maxpersist = RNS::Transport::path_table_maxpersist();
  reset_report.bridged_lora_to_tcp = firewall_state.packets_bridged_lora_to_tcp;
  reset_report.bridged_tcp_to_lora = firewall_state.packets_bridged_tcp_to_lora;
}

static void restore_path_caps_if_needed() {
  if (nominal_path_table_maxsize == 0 || nominal_path_table_maxpersist == 0) {
    return;
  }

  if (RNS::Transport::path_table_maxsize() != nominal_path_table_maxsize ||
      RNS::Transport::path_table_maxpersist() != nominal_path_table_maxpersist) {
    RNS::Transport::path_table_maxsize(nominal_path_table_maxsize);
    RNS::Transport::path_table_maxpersist(nominal_path_table_maxpersist);
    RNS::Transport::cull_path_table();
  }
}

static void trim_path_caps_for_pressure() {
  if (nominal_path_table_maxsize == 0 || nominal_path_table_maxpersist == 0) {
    return;
  }

  uint16_t trimmed_maxsize = nominal_path_table_maxsize;
  if (trimmed_maxsize > 8) {
    trimmed_maxsize = trimmed_maxsize / 2;
    if (trimmed_maxsize < 8) {
      trimmed_maxsize = 8;
    }
  }

  uint16_t trimmed_maxpersist = nominal_path_table_maxpersist;
  if (trimmed_maxpersist > 4) {
    trimmed_maxpersist = trimmed_maxpersist / 2;
    if (trimmed_maxpersist < 4) {
      trimmed_maxpersist = 4;
    }
  }

  if (trimmed_maxpersist > trimmed_maxsize) {
    trimmed_maxpersist = trimmed_maxsize;
  }

  if (trimmed_maxsize < RNS::Transport::path_table_maxsize() ||
      trimmed_maxpersist < RNS::Transport::path_table_maxpersist()) {
    RNS::Transport::path_table_maxsize(trimmed_maxsize);
    RNS::Transport::path_table_maxpersist(trimmed_maxpersist);
    RNS::Transport::cull_path_table();
  }
}

static void apply_heap_relief(uint8_t heap_stage) {
  if (heap_stage >= HEAP_STAGE_SHED) {
    RNS::Transport::drop_announce_queues();
    RNS::Transport::clear_caches_in_memory();  // clear packet hashlist, global blobs, rate table
  }

  if (heap_stage >= HEAP_STAGE_TRIM) {
    trim_path_caps_for_pressure();
  }

  RNS::Transport::clean_caches();
  RNS::Transport::cull_path_table();
}
#endif

#endif  // HAS_RNS

#ifdef FIREWALL_MODE
// The TCP interfaces (backbones and the local server) have a network: WiFi
// joined or running its own access point, or the USB Ethernet cable up with
// an address (EthernetUsb.h).
static bool network_is_up() {
  return (firewall_state.wifi_enabled && (wifi_is_connected() || wifi_mode == WR_WIFI_AP)) ||
         ethernet_usb::has_address();
}
#endif

void setup() {
#ifdef FIREWALL_MODE
  // Before anything uses USB serial: the port may still belong to the USB
  // host from before a software restart (EthernetUsb.h).
  ethernet_usb::boot_port_to_serial();
#endif

  // Create the Reticulum heap pool (PSRAM on the V4) now that the Arduino core
  // has brought PSRAM up. C++ static constructors run before that, so anything
  // they allocated came from malloc() and is freed there.
  RNS::Utilities::OS::init_heap();

  // Initialise serial communication
  memset(serialBuffer, 0, sizeof(serialBuffer));
  fifo_init(&serialFIFO, serialBuffer, CONFIG_UART_BUFFER_SIZE);

  Serial.begin(serial_baudrate);

  // CBA Safely wait for serial initialization
  while (!Serial) {
    if (millis() > 2000) {
      break;
    }
    delay(10);
  }
  // CBA Test
  delay(2000);

  #ifdef FIREWALL_MODE
    note_reset_report_boot_reason();
  #endif

  // Configure WDT
  #if MCU_VARIANT == MCU_ESP32
    esp_task_wdt_init(WDT_TIMEOUT, true); // enable panic so ESP32 restarts
    esp_task_wdt_add(NULL);               // add current thread to WDT watch
  #elif MCU_VARIANT == MCU_NRF52
    NRF_WDT->CONFIG         = 0x01;           // Configure WDT to run when CPU is asleep
    NRF_WDT->CRV            = WDT_TIMEOUT * 32768 + 1; // set timeout
    NRF_WDT->RREN           = 0x01;           // Enable the RR[0] reload register
    NRF_WDT->TASKS_START    = 1;              // Start WDT
  #endif

  #if MCU_VARIANT == MCU_ESP32
    boot_seq();
    EEPROM.begin(EEPROM_SIZE);
    Serial.setRxBufferSize(CONFIG_UART_BUFFER_SIZE);

    #if BOARD_MODEL == BOARD_TDECK
      pinMode(pin_poweron, OUTPUT);
      digitalWrite(pin_poweron, HIGH);

      pinMode(SD_CS, OUTPUT);
      pinMode(DISPLAY_CS, OUTPUT);
      digitalWrite(SD_CS, HIGH);
      digitalWrite(DISPLAY_CS, HIGH);

      pinMode(DISPLAY_BL_PIN, OUTPUT);
    #endif
  #endif

  #if MCU_VARIANT == MCU_NRF52
    #if BOARD_MODEL == BOARD_TECHO
      delay(200);
      pinMode(PIN_VEXT_EN, OUTPUT);
      digitalWrite(PIN_VEXT_EN, HIGH);
      pinMode(pin_btn_usr1, INPUT_PULLUP);
      pinMode(pin_btn_touch, INPUT_PULLUP);
      pinMode(PIN_LED_RED, OUTPUT);
      pinMode(PIN_LED_GREEN, OUTPUT);
      pinMode(PIN_LED_BLUE, OUTPUT);
      delay(200);
    #endif

    if (!eeprom_begin()) { Serial.write("EEPROM initialisation failed.\r\n"); }
  #endif

  // Seed the PRNG for CSMA R-value selection
  #if MCU_VARIANT == MCU_ESP32
    // On ESP32, get the seed value from the
    // hardware RNG
    unsigned long seed_val = (unsigned long)esp_random();
  #elif MCU_VARIANT == MCU_NRF52
    // On nRF, get the seed value from the
    // hardware RNG
    unsigned long seed_val = get_rng_seed();
  #else
    // Otherwise, get a pseudo-random seed
    // value from an unconnected analog pin
    //
    // CAUTION! If you are implementing the
    // firmware on a platform that does not
    // have a hardware RNG, you MUST take
    // care to get a seed value with enough
    // entropy at each device reset!
    unsigned long seed_val = analogRead(0);
  #endif
  randomSeed(seed_val);

  #if HAS_NP
    led_init();
  #endif

  #if MCU_VARIANT == MCU_NRF52 && HAS_NP == true
    boot_seq();
  #endif

  #if BOARD_MODEL != BOARD_RAK4631 && BOARD_MODEL != BOARD_HELTEC_T114 && BOARD_MODEL != BOARD_TECHO && BOARD_MODEL != BOARD_T3S3 && BOARD_MODEL != BOARD_TBEAM_S_V1 && BOARD_MODEL != BOARD_HELTEC32_V4 && BOARD_MODEL != BOARD_HELTEC32_V3
    // Some boards need to wait until the hardware UART is set up before booting
    // the full firmware. In the case of the RAK4631, Heltec T114, and Heltec V3,
    // the line below will wait until a serial connection is actually established
    // with a master. Thus, it is disabled on these platforms.
    while (!Serial);
  #endif

  serial_interrupt_init();

  // Configure input and output pins
  #if HAS_INPUT
    input_init();
  #endif

  #if HAS_NP == false
    pinMode(pin_led_rx, OUTPUT);
    pinMode(pin_led_tx, OUTPUT);
    #ifdef FIREWALL_MODE
      // Keep the LED off in Firewall Mode — the OLED is the status indicator.
      digitalWrite(pin_led_rx, LOW);
      digitalWrite(pin_led_tx, LOW);
    #endif
  #endif

  #if HAS_TCXO == true
    if (pin_tcxo_enable != -1) {
        pinMode(pin_tcxo_enable, OUTPUT);
        digitalWrite(pin_tcxo_enable, HIGH);
    }
  #endif

  // Initialise buffers
  memset(pbuf, 0, sizeof(pbuf));
  memset(cmdbuf, 0, sizeof(cmdbuf));
  
  memset(packet_queue, 0, sizeof(packet_queue));

  memset(packet_starts_buf, 0, sizeof(packet_starts_buf));
  fifo16_init(&packet_starts, packet_starts_buf, CONFIG_QUEUE_MAX_LENGTH);
  
  memset(packet_lengths_buf, 0, sizeof(packet_starts_buf));
  fifo16_init(&packet_lengths, packet_lengths_buf, CONFIG_QUEUE_MAX_LENGTH);

  #if PLATFORM == PLATFORM_ESP32 || PLATFORM == PLATFORM_NRF52
    modem_packet_queue = xQueueCreate(MODEM_QUEUE_SIZE, sizeof(modem_packet_t*));
  #endif

  // Set chip select, reset and interrupt
  // pins for the LoRa module
  #if MODEM == SX1276 || MODEM == SX1278
  LoRa->setPins(pin_cs, pin_reset, pin_dio, pin_busy);
  #elif MODEM == SX1262
  LoRa->setPins(pin_cs, pin_reset, pin_dio, pin_busy, pin_rxen);
  #elif MODEM == SX1280
  LoRa->setPins(pin_cs, pin_reset, pin_dio, pin_busy, pin_rxen, pin_txen);
  #endif
  
  #if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
    init_channel_stats();

    #if BOARD_MODEL == BOARD_T3S3
      #if MODEM == SX1280
        delay(300);
        LoRa->reset();
        delay(100);
      #endif
    #endif

    #if BOARD_MODEL == BOARD_XIAO_S3
      // Improve wakeup from sleep
      delay(300);
      LoRa->reset();
      delay(100);
    #endif

    // Check installed transceiver chip and
    // probe boot parameters.
    if (LoRa->preInit()) {
      modem_installed = true;
      
      #if HAS_INPUT
        // Skip quick-reset console activation
      #else
        uint32_t lfr = LoRa->getFrequency();
        if (lfr == 0) {
          // Normal boot
        } else if (lfr == M_FRQ_R) {
          // Quick reboot
          #if HAS_CONSOLE
            if (rtc_get_reset_reason(0) == POWERON_RESET) {
              console_active = true;
            }
          #endif
        } else {
          // Unknown boot
        }
        LoRa->setFrequency(M_FRQ_S);
      #endif

    } else {
      modem_installed = false;
    }
  #else
    // Older variants only came with SX1276/78 chips,
    // so assume that to be the case for now.
    modem_installed = true;
  #endif

  #if HAS_DISPLAY
    #if HAS_EEPROM
    if (EEPROM.read(eeprom_addr(ADDR_CONF_DSET)) != CONF_OK_BYTE) {
    #elif MCU_VARIANT == MCU_NRF52
    if (eeprom_read(eeprom_addr(ADDR_CONF_DSET)) != CONF_OK_BYTE) {
    #endif
      eeprom_update(eeprom_addr(ADDR_CONF_DSET), CONF_OK_BYTE);
      #if BOARD_MODEL == BOARD_TECHO
        eeprom_update(eeprom_addr(ADDR_CONF_DINT), 0x03);
      #else
        eeprom_update(eeprom_addr(ADDR_CONF_DINT), 0xFF);
      #endif
    }
    #if BOARD_MODEL == BOARD_TECHO
      display_add_callback(work_while_waiting);
    #endif

    display_unblank();
    disp_ready = display_init();
    if (disp_ready) {
      update_display();
    } else {
      headless_mode = true;
      Serial.println("[Headless] No display detected — running in headless mode");
    }
  #endif

  // LED solid on at boot for V3/V4 boards (with or without display).
  // In FIREWALL_MODE the OLED is the status indicator — keep the LED off.
  #if (BOARD_MODEL == BOARD_HELTEC32_V4 || BOARD_MODEL == BOARD_HELTEC32_V3) && !defined(FIREWALL_MODE)
    headless_led_solid();
  #endif

  // ── Firewall Mode: check if config portal is needed ──
  #ifdef FIREWALL_MODE
  {
    // Load LoRa config from EEPROM so the portal can show current values
    eeprom_conf_load();

    // Load firewall config so the portal can show current/default values
    firewall_load_config();

    // ── Bootloop detection ───────────────────────────────────────────────
    // Track rapid reboots in RTC memory. If the device reboots more than
    // BOOTLOOP_THRESHOLD times within BOOTLOOP_WINDOW_MS, force the config
    // portal so the user can fix bad settings.
    bool bootloop_detected = false;
    {
      uint32_t now = millis();
      if (bootloop_magic != BOOTLOOP_MAGIC) {
        // First boot or power cycle — initialize counter
        bootloop_magic = BOOTLOOP_MAGIC;
        bootloop_count = 1;
        bootloop_first_boot_ms = now;
      } else {
        bootloop_count++;
        // Check if we're within the time window
        if (bootloop_count >= BOOTLOOP_THRESHOLD) {
          Serial.printf("[RTNode] BOOTLOOP DETECTED: %lu reboots — forcing config portal\r\n", bootloop_count);
          bootloop_detected = true;
          // Reset counter so next reboot after config portal doesn't re-trigger
          bootloop_count = 0;
          bootloop_magic = 0;
        }
      }
    }

    // Enter config mode if: first boot with no config, OR button-triggered reboot,
    // OR bootloop detected
    bool app_marker_missing = !firewall_app_marker_valid();
    bool need_config = firewall_needs_config();
    bool config_requested = (firewall_config_request == FIREWALL_CONFIG_MAGIC);
    bool skip_config = (firewall_skip_config == FIREWALL_SKIP_MAGIC);
    firewall_config_request = 0;  // Clear flag immediately
    firewall_skip_config = 0;     // Clear skip flag immediately

    // Skip flag only suppresses a button-triggered re-entry, not a genuinely
    // unconfigured device.  If there's no config saved, always show the portal.
    if (skip_config && config_requested) {
      Serial.println("[RTNode] Skipping config portal — user requested normal boot");
      config_requested = false;
    }

    if (need_config || config_requested || bootloop_detected) {
      if (bootloop_detected) {
        Serial.println("[RTNode] Entering config portal due to bootloop recovery");
      } else if (config_requested) {
        Serial.println("[RTNode] Config mode requested via button hold");
      } else if (app_marker_missing) {
        Serial.println("[RTNode] RTNode app marker missing — previous firmware was not RTNode or config is unclaimed");
        Serial.println("[RTNode] Starting config portal to migrate settings into RTNode");
      } else {
        Serial.println("[RTNode] No configuration found — starting config portal");
      }
      config_portal_start();
      // Block here: only run the config portal until user saves and device reboots
      // Track button state for "off" action (1-3s press = sleep)
      bool wcc_btn_down = false;
      uint32_t wcc_btn_down_at = 0;
      while (config_portal_is_active()) {
        config_portal_loop();
        stamp_exchange_setup_poll();

        // Headless LED: slow ramp breathe effect during WCC mode
        headless_led_ramp();

        // Button handling: allow 1-3s press to turn off (deep sleep)
        // Next power-on boots to normal mode since firewall_config_request is cleared
        #if HAS_INPUT
        {
          int btn = digitalRead(pin_btn_usr1);
          if (btn == LOW && !wcc_btn_down) {
            wcc_btn_down = true;
            wcc_btn_down_at = millis();
          } else if (btn == HIGH && wcc_btn_down) {
            uint32_t held = millis() - wcc_btn_down_at;
            wcc_btn_down = false;
            if (held >= 700 && held <= 5000) {
              Serial.println("[RTNode] Button press in WCC mode — powering off");
              firewall_skip_config = FIREWALL_SKIP_MAGIC;  // Skip config on next boot
              headless_led_off();
              config_portal_stop();
              #if HAS_SLEEP
                sleep_now();
              #endif
            }
          }
        }
        #endif

        #if MCU_VARIANT == MCU_ESP32
          esp_task_wdt_reset();
        #endif
        delay(1);
      }
      // If we exit (shouldn't normally), reboot anyway
      ESP.restart();
    }
  }
  #endif

  #if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
    #if HAS_PMU == true
      pmu_ready = init_pmu();
    #endif

    #if HAS_BLUETOOTH || HAS_BLE == true
      #ifndef FIREWALL_MODE
        bt_init();
        bt_init_ran = true;
      #else
        // Firewall mode: release BT controller memory (~70KB)
        btStop();
        esp_bt_controller_mem_release(ESP_BT_MODE_BTDM);
      #endif
    #else
      #if defined(FIREWALL_MODE)
        // Even when BLE/BT are compile-time disabled (e.g. the V3 build),
        // the ESP32 BT controller is still loaded. Release its ~70KB of RAM,
        // unless Bluetooth peers are on (BleInterface.h): released memory
        // cannot come back without a reboot.
        #if defined(RTNODE_BLE)
        if (firewall_ble_enabled_in_eeprom() && !firewall_ble_has_psram()) {
          Serial.write("[BLE] off: this board's PSRAM did not start, and Bluetooth keeps its memory there\r\n");
        }
        if (!firewall_ble_enabled_in_eeprom() || !firewall_ble_has_psram())
        #endif
        {
          btStop();
          esp_bt_controller_mem_release(ESP_BT_MODE_BTDM);
          Serial.write("[RTNode] Released BT controller memory\r\n");
        }
      #endif
    #endif

    #ifdef FIREWALL_MODE
      // Initialize bt_devname for WiFi hostname when BT is disabled
      #if HAS_BLUETOOTH || HAS_BLE == true
      if (!bt_init_ran)
      #endif
      {
        uint8_t mac[6];
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        sprintf(bt_devname, "RNode %02X%02X", mac[4], mac[5]);
      }
    #endif

    if (console_active) {
      #if HAS_CONSOLE
        console_start();
      #else
        kiss_indicate_reset();
      #endif
    } else {
      #if HAS_WIFI
        wifi_mode = EEPROM.read(eeprom_addr(ADDR_CONF_WIFI));
        #ifdef FIREWALL_MODE
        // RTNode: the portal's WiFi setting decides. RNode's own saved mode
        // stays "station" once WiFi has been enabled, and started WiFi here
        // on every boot after the portal turned it off (2026-10-01).
        if (!firewall_state.wifi_enabled) { wifi_mode = WR_WIFI_OFF; }
        #endif
        if (wifi_mode == WR_WIFI_STA || wifi_mode == WR_WIFI_AP) { wifi_remote_init(); }
      #endif
      kiss_indicate_reset();
    }
  #endif

  #if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
    #if MODEM == SX1280
      avoid_interference = false;
    #else
      #if HAS_EEPROM
        uint8_t ia_conf = EEPROM.read(eeprom_addr(ADDR_CONF_DIA));
        if (ia_conf == 0x00) { avoid_interference = true; }
        else                 { avoid_interference = false; }
      #elif MCU_VARIANT == MCU_NRF52
        uint8_t ia_conf = eeprom_read(eeprom_addr(ADDR_CONF_DIA));
        if (ia_conf == 0x00) { avoid_interference = true; }
        else                 { avoid_interference = false; }
      #endif
    #endif
  #endif

  // Feed WDT before validation + radio start, which may take time
  #if MCU_VARIANT == MCU_ESP32
    esp_task_wdt_reset();
  #endif

  // Validate board health, EEPROM and config
  validate_status();

  if (op_mode != MODE_TNC) LoRa->setFrequency(0);

  // CBA SD
#ifdef HAS_SDCARD
  pinMode(SDCARD_MISO, INPUT_PULLUP);
  SDSPI.begin(SDCARD_SCLK, SDCARD_MISO, SDCARD_MOSI, SDCARD_CS);
  if (!SD.begin(SDCARD_CS, SDSPI)) {
      Serial.println("setupSDCard FAIL");
  } else {
      uint32_t cardSize = SD.cardSize() / (1024 * 1024);
      Serial.print("setupSDCard PASS . SIZE = ");
      Serial.print(cardSize / 1024.0);
      Serial.println(" GB");
      SD.remove("/logfile");
      SD.remove("/logfile.txt");
      SD.remove("/tracefile");
      SD.remove("/tracedetails");
      SD.remove("/tracefile.txt");
      SD.remove("/tracedetails.txt");
      Serial.println("DIR: /");
      File root = SD.open("/");
      File file = root.openNextFile();
      while(file){
          Serial.print("  FILE: ");
          Serial.println(file.name());
          file = root.openNextFile();
      }
  }
  delay(3000);
#endif

#ifdef HAS_RNS
  try {
    // Feed WDT before filesystem init (may format on first boot)
    #if MCU_VARIANT == MCU_ESP32
      esp_task_wdt_reset();
    #endif

    // CBA Init filesystem
#if defined(RNS_USE_FS)
    filesystem = new FileSystem();
    ((FileSystem*)filesystem.get())->init();
#else
    filesystem = new NoopFileSystem();
    ((FileSystem*)filesystem.get())->init();
#endif

    // Feed WDT after filesystem init
    #if MCU_VARIANT == MCU_ESP32
      esp_task_wdt_reset();
    #endif

    HEAD("Registering filesystem...", RNS::LOG_TRACE);
    RNS::Utilities::OS::register_filesystem(filesystem);

#ifndef NDEBUG
    //filesystem.remove_directory("/cache");
    //filesystem.remove_file("/destination_table");
    //filesystem.reformat();
    TRACE("Listing filesystem...");
#if defined(RNS_USE_FS)
    //FileSystem::listDir("/");
#endif
    TRACE("Finished listing");
    //TRACE("Dumping filesystem...");
    //FileSystem::dumpDir("/");
    //TRACE("Finished dumping");
    //reticulum.clear_caches();

    // CBA DEBUG
/*
    std::list<std::string> files = filesystem.list_directory("/cache");
    for (auto& file : files) {
      Serial.print("  FILE: ");
      Serial.println(file.c_str());
      //RNS::Bytes content = filesystem.read_file(file.c_str());
      //DEBUG(std::string("FILE: ") + file);
      //DEBUG(content.toString());
      }
*/
    TRACE("FILE: destination_table");
    RNS::Bytes content;
    if (filesystem.read_file("/destination_table", content) > 0) {
      TRACE(content.toString() + "\r\n");
    }
#endif  // NDEBUG

    // CBA Start RNS
    if (hw_ready) {
      // Feed WDT before RNS startup (identity generation + crypto can be slow)
      #if MCU_VARIANT == MCU_ESP32
        esp_task_wdt_reset();
      #endif

      RNS::setLogCallback(&on_log);
      RNS::Transport::set_receive_packet_callback(on_receive_packet);
      RNS::Transport::set_transmit_packet_callback(on_transmit_packet);

      Serial.write("Starting RNS...\r\n");
      RNS::loglevel(RNS::LOG_VERBOSE);
      //RNS::loglevel(RNS::LOG_TRACE);
      //RNS::loglevel(RNS::LOG_MEM);

      HEAD("Registering LoRA Interface...", RNS::LOG_TRACE);
      lora_interface_impl = new LoRaInterface();
      lora_interface = lora_interface_impl;
      RNS::Transport::register_interface(lora_interface);
      RNS::Transport::register_local_client_interface(lora_interface);

#ifdef FIREWALL_MODE
      // ── Firewall Mode: Load config and optionally set up WiFi + TCP ──
      HEAD("Firewall Mode: Initializing...", RNS::LOG_TRACE);

      // ESP32 has only ~324KB heap. Each path entry costs ~80 bytes.
      // With Reticulum's heap in PSRAM (V4) there is room for a LAN's worth:
      // at 24, a burst of new announces evicted paths still in use, and
      // links to them failed.
      RNS::Transport::path_table_maxsize(RNS::Utilities::OS::heap_in_psram() ? 256 : 24);
      RNS::Transport::path_table_maxpersist(12);
      nominal_path_table_maxsize = RNS::Transport::path_table_maxsize();
      nominal_path_table_maxpersist = RNS::Transport::path_table_maxpersist();
      firewall_load_config();

#ifdef RTNODE_BENCH
      // Bench build only (env rtnode_heltec_v4_bench): run the load harness
      // without touching saved settings. These change firewall_state in RAM;
      // nothing on this boot path writes it back, so reflashing a release
      // build restores the stored configuration unchanged.
      for (size_t slot = 0; slot < FIREWALL_BACKBONE_SLOTS; slot++) {
        firewall_state.backbones[slot].enabled = false;
      }
      firewall_state.ap_tcp_enabled = true;
      firewall_state.ap_tcp_port = 4242;
      Serial.write("[BENCH] overrides: backbones off, local TCP server on 4242 (saved settings untouched)\r\n");
#ifdef RTNODE_BENCH_WIFI_ON
      // WiFi tests on a node whose portal has WiFi off.
      firewall_state.wifi_enabled = true;
      Serial.write("[BENCH] overrides: WiFi on (saved settings untouched)\r\n");
#endif
#ifdef RTNODE_ETH_USB
      if (ethernet_usb::netlog::take_nowifi()) {
        // The network log's "restart nowifi": cable-only tests, one boot.
        firewall_state.wifi_enabled = false;
        ethernet_usb::log_line("[BENCH] overrides: WiFi off for this boot (network log command)");
      }
#endif
#if defined(RTNODE_BENCH_ETH_ON) && defined(RTNODE_ETH_USB)
      // Ethernet tests (USB_ETHERNET_PLAN.md) on a node whose portal has it off.
      firewall_state.eth_enabled = true;
      Serial.write("[BENCH] overrides: Ethernet on (saved settings untouched)\r\n");
#endif
#ifdef RTNODE_BENCH_MDNS_ON
      // mDNS tests (over WiFi and the cable) on a node whose portal has it off.
      firewall_state.mdns_enabled = true;
      Serial.write("[BENCH] overrides: mDNS on (saved settings untouched)\r\n");
#endif
#ifdef RTNODE_BENCH_PROBE
      // rnprobe tests without changing the saved switch: build with
      // -DRTNODE_BENCH_PROBE=0 (responder off) or =1 (on).
      firewall_state.probe_enabled = (RTNODE_BENCH_PROBE != 0);
      Serial.printf("[BENCH] overrides: rnprobe responder %s (saved settings untouched)\r\n",
                    firewall_state.probe_enabled ? "on" : "off");
#endif
#ifdef RTNODE_BENCH_WAN_HOST
      // WAN contract tests (tests/bench_contracts.py wan): backbone 1 goes to
      // a stand-in backbone on the bench (tests/wan-backbone/config), never a
      // public one. Build with PLATFORMIO_BUILD_FLAGS=
      // '-DRTNODE_BENCH_WAN_HOST=\"<bench machine>\" -DRTNODE_BENCH_WAN_PORT=4290'.
      firewall_state.backbones[0].enabled = true;
      strncpy(firewall_state.backbones[0].host, RTNODE_BENCH_WAN_HOST, sizeof(firewall_state.backbones[0].host) - 1);
      firewall_state.backbones[0].host[sizeof(firewall_state.backbones[0].host) - 1] = '\0';
      firewall_state.backbones[0].port = RTNODE_BENCH_WAN_PORT;
      Serial.printf("[BENCH] overrides: backbone 1 -> %s:%u (bench stand-in backbone)\r\n",
                    firewall_state.backbones[0].host, (unsigned)firewall_state.backbones[0].port);
#endif
#ifdef RTNODE_BENCH_ADVERT
      // Advert test build (env rtnode_heltec_v4_bench_advert,
      // tests/bench_advert_ifac.py): IFAC and advertising on with throwaway
      // credentials. publish_ifac stays as saved unless RTNODE_BENCH_PUBLISH_IFAC.
      firewall_state.ifac_enabled = true;
      strncpy(firewall_state.ifac_netname, "rtnode-bench", sizeof(firewall_state.ifac_netname) - 1);
      strncpy(firewall_state.ifac_passphrase, "bench-only-not-secret", sizeof(firewall_state.ifac_passphrase) - 1);
      firewall_state.advert_enabled = true;
#ifdef RTNODE_BENCH_PUBLISH_IFAC
      firewall_state.advert_publish_ifac = true;
#endif
      Serial.printf("[BENCH] overrides: IFAC and advert on (test credentials), publish_ifac=%d\r\n",
                    (int)firewall_state.advert_publish_ifac);
#endif
#endif

      // Bridge probe toggle to Transport (read before Transport::start())
      firewall_probe_enabled = firewall_state.probe_enabled;

      // Set up IFAC on the LoRa interface if configured
      if (firewall_state.ifac_enabled &&
          (firewall_state.ifac_netname[0] != '\0' || firewall_state.ifac_passphrase[0] != '\0')) {
        HEAD("Setting up IFAC on LoRa interface...", RNS::LOG_TRACE);
        lora_interface.setup_ifac(firewall_state.ifac_netname, firewall_state.ifac_passphrase);
        {
          char _ifac_msg[96];
          snprintf(_ifac_msg, sizeof(_ifac_msg), "IFAC configured: netname=%s, passphrase=%s",
                   firewall_state.ifac_netname[0] ? firewall_state.ifac_netname : "(none)",
                   firewall_state.ifac_passphrase[0] ? "***" : "(none)");
          HEAD(_ifac_msg, RNS::LOG_TRACE);
        }
      }

      // All interfaces use GATEWAY — allows announce forwarding in all modes
      lora_interface.mode(RNS::Type::Interface::MODE_FULL);

      // Start WiFi if enabled
      if (firewall_state.wifi_enabled) {
        if (!wifi_initialized) {
          if (wifi_mode != WR_WIFI_STA && wifi_mode != WR_WIFI_AP) {
            wifi_mode = WR_WIFI_STA;
            EEPROM.write(eeprom_addr(ADDR_CONF_WIFI), wifi_mode);
            EEPROM.commit();
          }
          wifi_remote_init();
        }
      } else {
        // Off means off: nothing before this point may have left it running.
        if (wifi_initialized) { wifi_remote_stop(); }
        wifi_mode = WR_WIFI_OFF;
        HEAD(firewall_state.eth_enabled ? "Firewall Mode: WiFi DISABLED"
                                        : "Firewall Mode: WiFi DISABLED (LoRa-only repeater)", RNS::LOG_TRACE);
      }

      // Wired Ethernet through a USB adapter (EthernetUsb.h): the USB port
      // becomes its host if Ethernet is on and no computer is on the port.
      // The DHCP name is the one WiFi gives the router (Remote.h).
      {
        char eth_hostname[10];
        memcpy(eth_hostname, bt_devname, 5);
        memcpy(eth_hostname + 5, bt_devname + 6, 4);
        eth_hostname[9] = 0;
        ethernet_usb::begin(firewall_state.eth_enabled, eth_hostname);
        firewall_state.eth_running = ethernet_usb::running();
      }

      // Register configured TCP backbone interfaces: on WiFi or the cable,
      // whichever is up (network_is_up()).
      size_t configured_backbones = 0;
      if (firewall_state.wifi_enabled || firewall_state.eth_running) {
        for (size_t slot = 0; slot < FIREWALL_BACKBONE_SLOTS; slot++) {
          FirewallBackboneSlot& backbone = firewall_state.backbones[slot];
          if (!backbone.enabled) {
            continue;
          }
          if (backbone.host[0] == '\0') {
            char _bm_msg[96];
            snprintf(_bm_msg, sizeof(_bm_msg), "Backbone %u enabled without host; skipping", (unsigned)(slot + 1));
            HEAD(_bm_msg, RNS::LOG_WARNING);
            backbone.enabled = false;
            continue;
          }

          char iface_name[24];
          snprintf(iface_name, sizeof(iface_name), "BackboneInterface%u", (unsigned)(slot + 1));
          tcp_interface_ptrs[slot] = new TcpInterface(
              TCP_IF_MODE_CLIENT,
              backbone.port,
              backbone.host,
              backbone.port,
              iface_name
          );
          tcp_rns_interfaces[slot] = tcp_interface_ptrs[slot];
          tcp_rns_interfaces[slot].mode(RNS::Type::Interface::MODE_FULL);
          tcp_rns_interfaces[slot].is_backbone(true);
          RNS::Transport::register_interface(tcp_rns_interfaces[slot]);
          configured_backbones++;

          char _bm_msg[128];
          snprintf(_bm_msg, sizeof(_bm_msg), "TCP backbone %u: client -> %s:%d",
                   (unsigned)(slot + 1), backbone.host, backbone.port);
          HEAD(_bm_msg, RNS::LOG_TRACE);
        }
      }

      if (configured_backbones == 0) {
        HEAD("Firewall Mode: TCP backbones DISABLED", RNS::LOG_TRACE);
      }

      // Register local TCP server if enabled. It listens on every interface,
      // so the cable's LAN reaches it as WiFi's does.
      if ((firewall_state.wifi_enabled || firewall_state.eth_running) && firewall_state.ap_tcp_enabled) {
        local_tcp_interface_ptr = new TcpInterface(
            TCP_IF_MODE_SERVER,
            firewall_state.ap_tcp_port,
            "",  // no target host for server mode
            0,
            "LocalTcpInterface"
        );
        // rnsd can be quiet for long stretches — use 10 min timeout
        // to prevent unnecessary reconnection cycles that leak lwIP memory
        local_tcp_interface_ptr->setReadTimeout(600000);
        local_tcp_rns_interface = local_tcp_interface_ptr;
        local_tcp_rns_interface.mode(RNS::Type::Interface::MODE_FULL);
        RNS::Transport::register_interface(local_tcp_rns_interface);
        // Register as local client interface so Transport forwards
        // announces, link packets, and proofs to TCP clients
        RNS::Transport::register_local_client_interface(local_tcp_rns_interface);

        {
          char _bm_msg[128];
          snprintf(_bm_msg, sizeof(_bm_msg), "Local TCP server: port %d (GATEWAY mode)",
                   firewall_state.ap_tcp_port);
          HEAD(_bm_msg, RNS::LOG_TRACE);
        }
      }
#endif

#ifdef RTNODE_BLE
      // Bluetooth LE peer slots: registered now, online when a peer arrives.
      if (firewall_state.ble_enabled && firewall_ble_has_psram()) {
        ble::register_interfaces();
      }
#endif

      // Feed WDT before Reticulum instance creation (loads caches, generates keys)
      #if MCU_VARIANT == MCU_ESP32
        esp_task_wdt_reset();
      #endif

      HEAD("Creating Reticulum instance...", RNS::LOG_TRACE);
      reticulum = RNS::Reticulum();
#ifdef FIREWALL_MODE
      // In firewall mode, transport is ALWAYS enabled
      reticulum.transport_enabled(true);
      // Transport::start() creates the rnprobe responder only when this is
      // set, so the settings page switch takes effect at the next boot.
      reticulum.probe_destination_enabled(firewall_probe_enabled);
      if (!firewall_probe_enabled) {
        HEAD("rnprobe responder off (settings page, Diagnostics)", RNS::LOG_NOTICE);
      }
#else
      reticulum.transport_enabled(op_mode == MODE_TNC);
      reticulum.probe_destination_enabled(true);
#endif
      reticulum.start();

#ifdef FIREWALL_MODE
      // Start TCP interfaces after Reticulum is running
      if (network_is_up()) {
        for (size_t slot = 0; slot < FIREWALL_BACKBONE_SLOTS; slot++) {
          if (tcp_interface_ptrs[slot]) {
            tcp_interface_ptrs[slot]->start();
          }
        }
        if (firewall_any_backbone_enabled()) {
          HEAD("Firewall Mode: TCP backbones started", RNS::LOG_TRACE);
        }
        if (local_tcp_interface_ptr) {
          local_tcp_interface_ptr->start();
          HEAD("Firewall Mode: Local TCP server started", RNS::LOG_TRACE);
        }
        if ((wifi_is_connected() || ethernet_usb::has_address()) && firewall_state.mdns_enabled) {
          uint16_t advert_port = firewall_state.ap_tcp_enabled ? firewall_state.ap_tcp_port : 0;
          mdns_service::start_sta_auto(firewall_state.mdns_hostname, advert_port);
        }
      } else if (firewall_state.wifi_enabled || firewall_state.eth_running) {
        HEAD("Firewall Mode: Waiting for the network before starting TCP interfaces", RNS::LOG_WARNING);
      }

      res::boot_report();
#if defined(HELTEC_V4_R8)
      if (heltec_v4_r8()) {
        Serial.printf("[R8] octal PSRAM running (%u KB): R8 pins, Vext GPIO40, LED GPIO46\r\n",
                      (unsigned)(ESP.getPsramSize() / 1024));
      } else {
        Serial.write("[R8] no octal PSRAM: not an R8, or its PSRAM did not start; V4 pins\r\n");
      }
#endif

      // ── Startup LAN probe ──────────────────────────────────────────────
      // Send a path request for our own transport identity on LoRa to trigger
      // local devices to announce themselves. This seeds the path table and
      // Whitelist 1 so the firewall knows about local devices immediately,
      // rather than waiting for them to transmit on their own schedule.
      {
        RNS::Identity transport_id = RNS::Transport::identity();
        if (transport_id) {
          HEAD("Sending startup path request on LAN interfaces to discover local devices...", RNS::LOG_NOTICE);
          // Send on the LoRa interface only (not backbone)
          RNS::Interface lora_iface = RNS::Transport::find_interface_from_hash(
              RNS::Identity::full_hash({"Interface[LoRaInterface]"}));
          if (lora_iface) {
            RNS::Transport::request_path(transport_id.hash(), lora_iface);
            HEAD("Startup LAN probe on LoRaInterface goes out once stamped", RNS::LOG_NOTICE);
          }
        }
      }
#endif

      // CBA load/create local destination for admin node
/*
      RNS::Identity identity = {RNS::Type::NONE};
      std::string local_identity_path = RNS::Reticulum::_storagepath + "/local_identity";
      if (RNS::Utilities::OS::file_exists(local_identity_path.c_str())) {
        identity = RNS::Identity::from_file(local_identity_path.c_str());
      }
      if (!identity) {
        RNS::verbose("No valid local identity in storage, creating...");
        identity = RNS::Identity();
        identity.to_file(local_identity_path.c_str());
      }
      else {
        RNS::verbose("Loaded local identity from storage");
      }
      RNS::Destination destination(identity, RNS::Type::Destination::IN, RNS::Type::Destination::SINGLE, "rnstransport", "local");
*/
      RNS::Destination destination(RNS::Transport::identity(), RNS::Type::Destination::IN, RNS::Type::Destination::SINGLE, "rnstransport", "local");

#ifdef FIREWALL_MODE
      // Cache this node's identity and probe destination hashes in RTC memory
      // so the captive-portal config page can show them without RNS running.
      {
        std::string h = RNS::Transport::identity().hash().toHex();
        size_t len = h.length();
        if (len > 32) len = 32;
        memcpy(rtc_node_hash_hex, h.c_str(), len);
        rtc_node_hash_hex[len] = '\0';
        rtc_node_hash_magic = NODE_HASH_RTC_MAGIC;

        RNS::Bytes probe_hash = RNS::Destination::hash(RNS::Transport::identity(), "rnstransport", "probe");
        std::string ph = probe_hash.toHex();
        size_t ph_len = ph.length();
        if (ph_len > 32) ph_len = 32;
        memcpy(rtc_probe_hash_hex, ph.c_str(), ph_len);
        rtc_probe_hash_hex[ph_len] = '\0';
        VERBOSEF("[RTNode] setup page probe destination: %s", rtc_probe_hash_hex);
      }

      // Initialise the Reticulum interface-discovery announcer. Per the
      // Reticulum manual (https://reticulum.network/manual/interfaces.html)
      // this announces this node and its parameters on the network so that
      // maps such as rmap.world can automatically place a pin for it. The
      // announcer is a no-op until the user has enabled "Advertise Device"
      // in the captive-portal configuration.
      advertise_init();
#ifdef RTNODE_BLE
      if (firewall_state.ble_enabled && firewall_ble_has_psram()) {
        ble::start();
      }
      firewall_state.ble_running = ble::is_started();
#endif
#endif

      HEAD("RNS is READY!", RNS::LOG_TRACE);
#ifdef FIREWALL_MODE
      HEAD("*** FIREWALL MODE ACTIVE ***", RNS::LOG_TRACE);
      HEAD("RNS transport is ENABLED (firewall mode active)", RNS::LOG_TRACE);
      HEAD("LoRa Interface: MODE_FULL", RNS::LOG_TRACE);
      {
        char _bm_info[128];
        if (firewall_any_backbone_enabled()) {
          snprintf(_bm_info, sizeof(_bm_info), "TCP Backbones: %u configured",
                   (unsigned)firewall_backbone_enabled_count());
          HEAD(_bm_info, RNS::LOG_TRACE);
        } else {
          HEAD("TCP Backbones: DISABLED", RNS::LOG_TRACE);
        }
        if (firewall_state.ap_tcp_enabled) {
          snprintf(_bm_info, sizeof(_bm_info), "Local TCP Server: port %d (FULL mode)",
                   firewall_state.ap_tcp_port);
          HEAD(_bm_info, RNS::LOG_TRACE);
        }
        if (!firewall_state.wifi_enabled && !firewall_state.eth_running) {
          HEAD("WiFi: DISABLED (LoRa-only repeater)", RNS::LOG_TRACE);
        } else if (!firewall_state.wifi_enabled) {
          HEAD("WiFi: DISABLED; Ethernet carries the TCP interfaces", RNS::LOG_TRACE);
        }
      }
#endif
      if (op_mode == MODE_TNC) {
        HEAD("RNS transport mode is ENABLED", RNS::LOG_TRACE);
        TRACEF("Frequency: %d Hz", lora_freq);
        TRACEF("Bandwidth: %d Hz", lora_bw);
        TRACEF("TX Power: %d dBm", lora_txp);
        TRACEF("Spreading Factor: %d", lora_sf);
        TRACEF("Coding Rate: %d", lora_cr);
      }
      else {
        HEAD("RNS transport mode is DISABLED", RNS::LOG_INFO);
        HEAD("Configure TNC mode with radio configuration to enable RNS transport", RNS::LOG_INFO);
      }
      //RNS::loglevel(RNS::LOG_NONE);
    }
    else {
      HEAD("RNS is inoperable because hardware is not ready!", RNS::LOG_ERROR);
      HEAD("Check firmware signature and eeprom provisioning", RNS::LOG_ERROR);
      // CBA Clear cached files just in case cached files are responsible for failure
  		//reticulum.clear_caches();
    }
  }
  catch (std::exception& e) {
    ERROR("RNS startup failed: " + std::string(e.what()));
  }
#endif  // HAS_RNS
}

void lora_receive() {
  if (!implicit) {
    LoRa->receive();
  } else {
    LoRa->receive(implicit_l);
  }
}

// Hands one received packet to RNS and the host. buf is the packet's own
// copy, never pbuf on ESP32/nRF52: pbuf may hold the first half of a split
// packet that is still arriving.
inline void kiss_write_packet(const uint8_t *buf, uint16_t len) {

#ifdef HAS_RNS
  TRACEF("Received %d byte packet", len);
  // CBA send packet received over LoRa to RNS in addition to connected client
  // CBA RESERVE
  //RNS::Bytes data();
  RNS::Bytes data(512);
  for (uint16_t i = 0; i < len; i++) {
    data << buf[i];
  }
  lora_interface.handle_incoming(data);
#endif

  serial_write(FEND);
  serial_write(CMD_DATA);
  
  for (uint16_t i = 0; i < len; i++) {
    uint8_t byte = buf[i];
    if (byte == FEND) { serial_write(FESC); byte = TFEND; }
    if (byte == FESC) { serial_write(FESC); byte = TFESC; }
    serial_write(byte);
  }

  serial_write(FEND);

  #if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
    packet_ready = false;
  #endif

  #if MCU_VARIANT == MCU_ESP32
    #if HAS_BLE
      bt_flush();
    #endif
  #endif
}

// Split-packet reassembly (receive_callback): the first frame is always full,
// and the second follows straight after it, so it is over within one full
// frame's airtime; the slack covers a slow loop() pass before pollDio0().
#define SPLIT_FIRST_LEN (SINGLE_MTU - HEADER_L)
uint32_t split_started_ms = 0;

inline uint32_t split_window_ms() {
  return (uint32_t)(lora_us_per_byte * SINGLE_MTU / 1000.0f) + lora_preamble_time_ms + lora_header_time_ms + 1000;
}

inline void getPacketData(uint16_t len) {
  #if MCU_VARIANT != MCU_NRF52
    while (len-- && read_len < MTU) {
      pbuf[read_len++] = LoRa->read();
    }  
  #else
    BaseType_t int_mask = taskENTER_CRITICAL_FROM_ISR();
    while (len-- && read_len < MTU) {
      pbuf[read_len++] = LoRa->read();
    }
    taskEXIT_CRITICAL_FROM_ISR(int_mask);
  #endif
}

void ISR_VECT receive_callback(int packet_size) {
  #if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
    BaseType_t int_mask;
  #endif

  if (!promisc) {
    // The standard operating mode allows large
    // packets with a payload up to 500 bytes,
    // by combining two raw LoRa packets.
    // We read the 1-byte header and extract
    // packet sequence number and split flags
    uint8_t header   = LoRa->read(); packet_size--;
    uint8_t sequence = packetSequence(header);
    bool    ready    = false;

    // A split packet is two frames sent back to back: the first always
    // full (SPLIT_FIRST_LEN bytes after the header), the second 1 to
    // SPLIT_FIRST_LEN. A frame that fits neither role is half of a packet
    // whose other half we missed (we were transmitting, or it collided).
    // Taken as a first part, it left stale bytes in pbuf for the next split
    // packet with the same 4-bit sequence to be glued onto.
    if (seq != SEQ_UNSET && millis() - split_started_ms > split_window_ms()) {
      // The second half never came.
      seq = SEQ_UNSET;
      read_len = 0;
      res::note_lora_split_drop();
    }

    if (isSplitPacket(header) && packet_size == 0) {
      // Trailing empty frame some transmitters add after a split whose
      // size is an exact multiple of the frame cap. Nothing to keep.

    } else if (isSplitPacket(header) && seq != SEQ_UNSET && seq == sequence) {
      // This is the second part of a split
      // packet, so we add it to the buffer
      // and set the ready flag.
      #if MCU_VARIANT != MCU_ESP32 && MCU_VARIANT != MCU_NRF52
        last_rssi = (last_rssi+LoRa->packetRssi())/2;
        last_snr_raw = (last_snr_raw+LoRa->packetSnrRaw())/2;
      #endif

      getPacketData(packet_size);
      last_seq = sequence;
      seq = SEQ_UNSET;
      ready = true;

    } else if (isSplitPacket(header) && packet_size == SPLIT_FIRST_LEN) {
      // The first part of a split packet (replacing any first part whose
      // second never came).
      if (seq != SEQ_UNSET) { res::note_lora_split_drop(); }
      #if MCU_VARIANT == MCU_NRF52
        int_mask = taskENTER_CRITICAL_FROM_ISR(); read_len = 0; taskEXIT_CRITICAL_FROM_ISR(int_mask);
      #else
        read_len = 0;
      #endif
      seq = sequence;
      split_started_ms = millis();

      #if MCU_VARIANT != MCU_ESP32 && MCU_VARIANT != MCU_NRF52
        last_rssi = LoRa->packetRssi();
        last_snr_raw = LoRa->packetSnrRaw();
      #endif

      getPacketData(packet_size);

    } else if (isSplitPacket(header)) {
      // A second part with no first part: drop it. Any split in progress
      // is left to complete or time out.
      res::note_lora_split_drop();

    } else if (!isSplitPacket(header)) {
      // This is not a split packet, so we
      // just read it and set the ready
      // flag to true.

      if (seq != SEQ_UNSET) {
        // A split-packet reassembly is in progress.  Deliver this
        // non-split packet through a side channel without touching
        // pbuf or seq — read straight from the LoRa FIFO into a
        // modem_packet allocation.
        #if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
        {
          modem_packet_t *mp = modem_packet_alloc(packet_size);
          if (mp) {
            #if MCU_VARIANT == MCU_ESP32
              mp->snr_raw = LoRa->packetSnrRaw();
              mp->rssi    = LoRa->packetRssi(mp->snr_raw);
            #endif
            mp->len = packet_size;
            for (uint16_t i = 0; i < packet_size; i++) {
              mp->data[i] = LoRa->read();
            }
            if (!modem_packet_queue
                || xQueueSendFromISR(modem_packet_queue, &mp, NULL) != pdPASS) {
              modem_packet_free(mp);
            }
          }
          // pbuf, read_len, and seq are untouched — frame 2 will
          // still match when it arrives.
        }
        #else
          // On single-threaded MCUs we cannot easily buffer a
          // side-channel delivery, so fall back to the original
          // behaviour: the in-progress split is discarded.
          // (RTNode targets ESP32 / nRF52, so this path is
          //  not exercised in Firewall Mode.)
          #if MCU_VARIANT == MCU_NRF52
            int_mask = taskENTER_CRITICAL_FROM_ISR(); read_len = 0; taskEXIT_CRITICAL_FROM_ISR(int_mask);
          #else
            read_len = 0;
          #endif
          seq = SEQ_UNSET;

          #if MCU_VARIANT != MCU_ESP32 && MCU_VARIANT != MCU_NRF52
            last_rssi = LoRa->packetRssi();
            last_snr_raw = LoRa->packetSnrRaw();
          #endif

          getPacketData(packet_size);
          ready = true;
        #endif
      } else {
        #if MCU_VARIANT != MCU_ESP32 && MCU_VARIANT != MCU_NRF52
          last_rssi = LoRa->packetRssi();
          last_snr_raw = LoRa->packetSnrRaw();
        #endif

        getPacketData(packet_size);
        ready = true;
      }
    }

    if (ready) {
      #if MCU_VARIANT != MCU_ESP32 && MCU_VARIANT != MCU_NRF52
        // We first signal the RSSI of the
        // recieved packet to the host.
        kiss_indicate_stat_rssi();
        kiss_indicate_stat_snr();

        // And then write the entire packet
        kiss_write_packet(pbuf, read_len); read_len = 0;
      
      #else
        // Allocate packet struct, but abort if there
        // is not enough memory available.
        modem_packet_t *modem_packet = modem_packet_alloc(read_len);
        if(!modem_packet) { memory_low = true; return; }

        // Get packet RSSI and SNR
        #if MCU_VARIANT == MCU_ESP32
          modem_packet->snr_raw = LoRa->packetSnrRaw();
          modem_packet->rssi = LoRa->packetRssi(modem_packet->snr_raw);
        #endif
        // Send packet to event queue, but free the
        // allocated memory again if the queue is
        // unable to receive the packet.
        modem_packet->len = read_len;
        memcpy(modem_packet->data, pbuf, read_len); read_len = 0;
        if (!modem_packet_queue || xQueueSendFromISR(modem_packet_queue, &modem_packet, NULL) != pdPASS) {
          modem_packet_free(modem_packet);
        }
      #endif
    }  
  } else {
    // In promiscuous mode, raw packets are
    // output directly to the host
    read_len = 0;

    #if MCU_VARIANT != MCU_ESP32 && MCU_VARIANT != MCU_NRF52
      last_rssi = LoRa->packetRssi();
      last_snr_raw = LoRa->packetSnrRaw();
      getPacketData(packet_size);

      // We first signal the RSSI of the
      // recieved packet to the host.
      kiss_indicate_stat_rssi();
      kiss_indicate_stat_snr();

      // And then write the entire packet
      kiss_write_packet(pbuf, read_len);

    #else
      getPacketData(packet_size);
      packet_ready = true;
    #endif
  }
}

bool startRadio() {
  update_radio_lock();
  if (!radio_online && !console_active) {
    if (!radio_locked && hw_ready) {
      if (!LoRa->begin(lora_freq)) {
        // The radio could not be started.
        // Indicate this failure over both the
        // serial port and with the onboard LEDs
        radio_error = true;
        kiss_indicate_error(ERROR_INITRADIO);
        led_indicate_error(0);
        return false;
      } else {
        radio_online = true;

        init_channel_stats();

        setTXPower();
        setBandwidth();
        setSpreadingFactor();
        setCodingRate();
        getFrequency();

        LoRa->enableCrc();
        LoRa->onReceive(receive_callback);
        lora_receive();

        // Flash an info pattern to indicate
        // that the radio is now on
        kiss_indicate_radiostate();
        led_indicate_info(3);
        return true;
      }

    } else {
      // Flash a warning pattern to indicate
      // that the radio was locked, and thus
      // not started
      radio_online = false;
      kiss_indicate_radiostate();
      led_indicate_warning(3);
      return false;
    }
  } else {
    // If radio is already on, we silently
    // ignore the request.
    kiss_indicate_radiostate();
    return true;
  }
}

void stopRadio() {
  LoRa->end();
  radio_online = false;
}

void update_radio_lock() {
  if (lora_freq != 0 && lora_bw != 0 && lora_txp != 0xFF && lora_sf != 0) {
    radio_locked = false;
  } else {
    radio_locked = true;
  }
}

bool queue_full() { return (queue_height >= CONFIG_QUEUE_MAX_LENGTH || queued_bytes >= CONFIG_QUEUE_SIZE); }

volatile bool queue_flushing = false;
void flush_queue(void) {
  if (!queue_flushing) {
    queue_flushing = true;
    led_tx_on();

    #if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
    while (!fifo16_isempty(&packet_starts)) {
    #else
    while (!fifo16_isempty_locked(&packet_starts)) {
    #endif

      uint16_t start = fifo16_pop(&packet_starts);
      uint16_t length = fifo16_pop(&packet_lengths);

      if (length >= MIN_L && length <= MTU) {
        for (uint16_t i = 0; i < length; i++) {
          uint16_t pos = (start+i)%CONFIG_QUEUE_SIZE;
          tbuf[i] = packet_queue[pos];
        }

        transmit(length);
      }
    }

    lora_receive(); led_tx_off();
  }

  queue_height = 0;
  queued_bytes = 0;

  #if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
    update_airtime();
  #endif

  queue_flushing = false;

  #if HAS_DISPLAY
    display_tx = true;
  #endif
}

void pop_queue() {
  if (!queue_flushing) {
    queue_flushing = true; led_tx_on();

    #if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
    if (!fifo16_isempty(&packet_starts)) {
    #else
    if (!fifo16_isempty_locked(&packet_starts)) {
    #endif

      uint16_t start = fifo16_pop(&packet_starts);
      uint16_t length = fifo16_pop(&packet_lengths);
      if (length >= MIN_L && length <= MTU) {
        for (uint16_t i = 0; i < length; i++) {
          uint16_t pos = (start+i)%CONFIG_QUEUE_SIZE;
          tbuf[i] = packet_queue[pos];
        }

        transmit(length);
      }
      queue_height -= 1;
      queued_bytes -= length;
    }

    lora_receive(); led_tx_off();
  }

  #if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
    update_airtime();
  #endif

  queue_flushing = false;

  #if HAS_DISPLAY
    display_tx = true;
  #endif
}

void add_airtime(uint16_t written) {
  #if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
    float lora_symbols = 0;
    float packet_cost_ms = 0.0;
    int ldr_opt = 0; if (lora_low_datarate) ldr_opt = 1;

    #if MODEM == SX1276 || MODEM == SX1278
      lora_symbols += (8*written + PHY_CRC_LORA_BITS - 4*lora_sf + 8 + PHY_HEADER_LORA_SYMBOLS);
      lora_symbols /=                          4*(lora_sf-2*ldr_opt);
      lora_symbols *= lora_cr;
      lora_symbols += lora_preamble_symbols + 0.25 + 8;
      packet_cost_ms += lora_symbols * lora_symbol_time_ms;
      
    #elif MODEM == SX1262 || MODEM == SX1280
      if (lora_sf < 7) {
        lora_symbols += (8*written + PHY_CRC_LORA_BITS - 4*lora_sf + PHY_HEADER_LORA_SYMBOLS);
        lora_symbols /=                              4*lora_sf;
        lora_symbols *= lora_cr;
        lora_symbols += lora_preamble_symbols + 2.25 + 8;
        packet_cost_ms += lora_symbols * lora_symbol_time_ms;

      } else {
        lora_symbols += (8*written + PHY_CRC_LORA_BITS - 4*lora_sf + 8 + PHY_HEADER_LORA_SYMBOLS);
        lora_symbols /=                         4*(lora_sf-2*ldr_opt);
        lora_symbols *= lora_cr;
        lora_symbols += lora_preamble_symbols + 0.25 + 8;
        packet_cost_ms += lora_symbols * lora_symbol_time_ms;
      }
    
    #endif

    uint16_t cb = current_airtime_bin();
    uint16_t nb = cb+1; if (nb == AIRTIME_BINS) { nb = 0; }
    airtime_bins[cb] += packet_cost_ms;
    airtime_bins[nb] = 0;

  #endif
}

void update_airtime() {
  #if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
    uint16_t cb = current_airtime_bin();
    uint16_t pb = cb-1; if (cb-1 < 0) { pb = AIRTIME_BINS-1; }
    uint16_t nb = cb+1; if (nb == AIRTIME_BINS) { nb = 0; }
    airtime_bins[nb] = 0; airtime = (float)(airtime_bins[cb]+airtime_bins[pb])/(2.0*AIRTIME_BINLEN_MS);

    uint32_t longterm_airtime_sum = 0;
    for (uint16_t bin = 0; bin < AIRTIME_BINS; bin++) { longterm_airtime_sum += airtime_bins[bin]; }
    longterm_airtime = (float)longterm_airtime_sum/(float)AIRTIME_LONGTERM_MS;

    float longterm_channel_util_sum = 0.0;
    for (uint16_t bin = 0; bin < AIRTIME_BINS; bin++) { longterm_channel_util_sum += longterm_bins[bin]; }
    longterm_channel_util = (float)longterm_channel_util_sum/(float)AIRTIME_BINS;

    #if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
      update_csma_parameters();
    #endif

    kiss_indicate_channel_stats();
  #endif
}

void transmit(uint16_t size) {
  res::Timed res_lora_tx(res::LORA_TX);
  VERBOSEF("[LoRa] TXSTART %u bytes", size);
  if (radio_online) {
    if (!promisc) {
      uint16_t  written = 0;
      uint8_t header  = random(256) & 0xF0;
      if (size > SINGLE_MTU - HEADER_L) { header = header | FLAG_SPLIT; }

      LoRa->beginPacket();
      LoRa->write(header); written++;

      for (uint16_t i=0; i < size; i++) {
        LoRa->write(tbuf[i]); written++;

        if (written == 255 && isSplitPacket(header) && (i + 1 < size)) {
          if (!LoRa->endPacket()) {
            kiss_indicate_error(ERROR_MODEM_TIMEOUT);
            kiss_indicate_error(ERROR_TXFAILED);
            led_indicate_error(5);
            hard_reset();
          }

          add_airtime(written);
          LoRa->beginPacket();
          LoRa->write(header);
          written = 1;
        }
      }

      if (!LoRa->endPacket()) {
        kiss_indicate_error(ERROR_MODEM_TIMEOUT);
        kiss_indicate_error(ERROR_TXFAILED);
        led_indicate_error(5);
        hard_reset();
      }

      add_airtime(written);

    } else {
      led_tx_on(); uint16_t written = 0;
      if (size > SINGLE_MTU) { size = SINGLE_MTU; }
      if (!implicit) { LoRa->beginPacket(); }
      else           { LoRa->beginPacket(size); }
      for (uint16_t i=0; i < size; i++) { LoRa->write(tbuf[i]); written++; }
      LoRa->endPacket(); add_airtime(written);
    }

  } else { kiss_indicate_error(ERROR_TXFAILED); led_indicate_error(5); }
}

#ifdef FIREWALL_MODE
// ── Event-driven LoRa TX (PERFORMANCE_STRATEGY.md, #43) ─────────────────────
// transmit() above waits out each frame's airtime and flush_queue() sends the
// whole queue back to back, so loop() stood still for up to a minute and the
// task watchdog fired. Here one queued packet is started at a time; loop()
// carries on, and the SX1262's TxDone interrupt (seen in pollDio0()) finishes
// the frame. CSMA runs again before every packet.
struct LoraTxJob {
  bool     active;
  uint8_t  header;
  uint16_t size;          // payload bytes in tbuf
  uint16_t sent;          // payload bytes already handed to the radio
  uint16_t frame_bytes;   // bytes in the frame on air, for add_airtime()
  uint32_t started_ms;
};
LoraTxJob lora_tx_job = {};

bool lora_tx_busy() { return lora_tx_job.active; }

// Channel activity detection right before each send (James, 2026-12-01: "Yes,
// try it"; RETICULUM_BEHAVIOUR.md §9). medium_free() hears a packet only from
// its preamble, so a radio that was sending, or had just turned back to
// listening, when another packet began takes the channel as free for the rest
// of it. The SX1262's CAD hears LoRa symbols mid-packet too, in a few symbol
// times. Only for the SX1262; other radios send as before.
#if MODEM == SX1262
static bool cad_running = false;
static uint32_t cad_started_ms = 0;
static uint32_t cad_clear = 0;
static uint32_t cad_heard = 0;
// A CadDone that never comes: the check counts as hearing something.
static const uint32_t CAD_WAIT_MS = 500;
bool lora_cad_running() { return cad_running; }
#else
bool lora_cad_running() { return false; }
#endif

// Writes the next frame (header plus up to 254 payload bytes, as transmit()
// splits) and puts it on air.
void lora_tx_start_frame() {
  res::Timed res_lora_tx(res::LORA_TX);
  uint16_t chunk = lora_tx_job.size - lora_tx_job.sent;
  if (chunk > SINGLE_MTU - HEADER_L) { chunk = SINGLE_MTU - HEADER_L; }
  LoRa->beginPacket();
  LoRa->write(lora_tx_job.header);
  LoRa->write(&tbuf[lora_tx_job.sent], chunk);
  lora_tx_job.sent += chunk;
  lora_tx_job.frame_bytes = chunk + HEADER_L;
  lora_tx_job.started_ms = millis();
  LoRa->startTransmit();
}

// Pops one packet into tbuf and starts sending it: a proof waiting first
// (RETICULUM_BEHAVIOUR.md §8), else the oldest packet in the queue. False when
// nothing went on the air.
bool lora_tx_start_queued() {
  uint16_t length;
  if (proof_count > 0) {
    length = proof_lengths[proof_head];
    memcpy(tbuf, proof_queue[proof_head], length);
    proof_head = (proof_head + 1) % PROOF_QUEUE_MAX;
    proof_count--;
    queue_height -= 1;
    if (!radio_online) { return false; }
  } else {
    if (fifo16_isempty(&packet_starts)) { return false; }
    uint16_t start = fifo16_pop(&packet_starts);
    length = fifo16_pop(&packet_lengths);
    queue_height -= 1;
    queued_bytes -= length;
    if (length < MIN_L || length > MTU || !radio_online) { return false; }

    for (uint16_t i = 0; i < length; i++) {
      tbuf[i] = packet_queue[(start + i) % CONFIG_QUEUE_SIZE];
    }
  }
  VERBOSEF("[LoRa] TXSTART %u bytes", length);
  lora_tx_job.active = true;
  lora_tx_job.header = random(256) & 0xF0;
  if (length > SINGLE_MTU - HEADER_L) { lora_tx_job.header |= FLAG_SPLIT; }
  lora_tx_job.size = length;
  lora_tx_job.sent = 0;
  led_tx_on();
  lora_tx_start_frame();
  return true;
}

// Called from loop() after pollDio0(): finishes a frame on TxDone.
void lora_tx_service() {
  if (!lora_tx_job.active) { return; }
  if (LoRa->takeTxDone()) {
    add_airtime(lora_tx_job.frame_bytes);
    if (lora_tx_job.sent < lora_tx_job.size) {
      lora_tx_start_frame();   // second half of a split packet, as transmit() does
      return;
    }
    lora_tx_job.active = false;
    lora_receive();
    led_tx_off();
    update_airtime();
    #if HAS_DISPLAY
      display_tx = true;
    #endif
    return;
  }
  // A frame that has not finished long after its airtime means the modem is
  // gone — the same fault endPacket() reports after LORA_MODEM_TIMEOUT_MS.
  if (millis() - lora_tx_job.started_ms > LORA_MODEM_TIMEOUT_MS) {
    lora_tx_job.active = false;
    kiss_indicate_error(ERROR_MODEM_TIMEOUT);
    kiss_indicate_error(ERROR_TXFAILED);
    led_indicate_error(5);
    hard_reset();
  }
}
#if MODEM == SX1262
void lora_cad_start() {
  cad_running = true;
  cad_started_ms = millis();
  LoRa->startCad();
}

// Called from loop() after pollDio0(): on the check's result the packet goes
// on the air, or the queue waits for the channel again (DIFS and a new random
// wait); the check runs again before the next try.
void lora_cad_service() {
  if (!cad_running) { return; }
  int result = LoRa->takeCadResult();
  if (result < 0) {
    if (millis() - cad_started_ms < CAD_WAIT_MS) { return; }
    WARNINGF("[LoRa] CAD gave no result in %lu ms; counted as heard", (unsigned long)CAD_WAIT_MS);
    result = 1;
  }
  cad_running = false;
  cw_wait_passed = 0; csma_cw = -1; difs_wait_start = -1; cw_wait_start = -1;
  if (result == 0) {
    cad_clear++;
    if (!lora_tx_start_queued()) { lora_receive(); }
  } else {
    cad_heard++;
    VERBOSEF("[LoRa] TX BLOCKED: CAD heard a transmission under way (%lu of %lu checks)",
             (unsigned long)cad_heard, (unsigned long)(cad_heard + cad_clear));
    lora_receive();
  }
}
#else
void lora_cad_service() {}
#endif

#endif

#ifdef FIREWALL_MODE
// The web flasher's stamp exchange (StampExchange.h). serial_write() sends
// nothing in firewall mode, where the USB serial port carries the log, so
// each answer goes out in one Serial.write among the log lines.
static void stamp_exchange_send(uint8_t command, const uint8_t* payload, size_t size) {
  static uint8_t frame[RNS::Stamps::Exchange::FRAME_CAPACITY];
  size_t n = RNS::Stamps::Exchange::frame(command, payload, size, frame, sizeof(frame));
  if (n > 0) Serial.write(frame, n);
}

static void stamp_exchange_ask() {
  using namespace RNS::Stamps;
  uint8_t payload[Exchange::ASK_ANSWER_MAX_SIZE];
  size_t size = 0;
  if (!advertise_initialised) {
    payload[size++] = Exchange::STARTING;
  } else {
    payload[size++] = Exchange::READY;
    for (const RNS::Bytes& material : RNS::Transport::announce_stamps_needed()) {
      if (size + ANNOUNCE_MATERIAL_SIZE > sizeof(payload) || material.size() != ANNOUNCE_MATERIAL_SIZE) break;
      memcpy(payload + size, material.data(), ANNOUNCE_MATERIAL_SIZE);
      size += ANNOUNCE_MATERIAL_SIZE;
    }
  }
  stamp_exchange_send(CMD_STAMP_ASK, payload, size);
}

// The setup portal runs before Reticulum has an identity, so there is
// nothing to stamp yet: an ask gets "starting", and the web flasher waits
// for the restart that follows setup.
void stamp_exchange_setup_poll() {
  static bool frame_start = false;
  while (Serial.available() > 0) {
    uint8_t b = Serial.read();
    if (frame_start && b == CMD_STAMP_ASK) stamp_exchange_ask();
    frame_start = (b == FEND);
  }
}

// cmdbuf holds the destination hash and the stamp.
static void stamp_exchange_give() {
  using namespace RNS::Stamps;
  uint8_t payload[Exchange::GIVE_ANSWER_SIZE];
  payload[0] = advertise_initialised
    ? RNS::Transport::give_announce_stamp(RNS::Bytes(cmdbuf, HASH_SIZE), cmdbuf + HASH_SIZE)
    : Exchange::ANSWER_STARTING;
  memcpy(payload + 1, cmdbuf, HASH_SIZE);
  stamp_exchange_send(CMD_STAMP_GIVE, payload, sizeof(payload));
}
#endif

void serial_callback(uint8_t sbyte) {
  if (IN_FRAME && sbyte == FEND && command == CMD_DATA) {
    IN_FRAME = false;

    if (!fifo16_isfull(&packet_starts) && queued_bytes < CONFIG_QUEUE_SIZE) {
        uint16_t s = current_packet_start;
        int16_t e = queue_cursor-1; if (e == -1) e = CONFIG_QUEUE_SIZE-1;
        uint16_t l;

        if (s != e) { l = (s < e) ? e - s + 1 : CONFIG_QUEUE_SIZE - s + e + 1; }
        else        { l = 1; }

        if (l >= MIN_L) {
            queue_height++;
            fifo16_push(&packet_starts, s);
            fifo16_push(&packet_lengths, l);
            current_packet_start = queue_cursor;
        }
    }

  } else if (sbyte == FEND) {
    IN_FRAME = true;
    command = CMD_UNKNOWN;
    frame_len = 0;
  } else if (IN_FRAME && frame_len < MTU) {
    // Have a look at the command byte first
    if (frame_len == 0 && command == CMD_UNKNOWN) {
        command = sbyte;
    } else if (command == CMD_DATA) {
        if (bt_state != BT_STATE_CONNECTED) {
          cable_state = CABLE_STATE_CONNECTED;
        }
        if (sbyte == FESC) {
            ESCAPE = true;
        } else {
            if (ESCAPE) {
                if (sbyte == TFEND) sbyte = FEND;
                if (sbyte == TFESC) sbyte = FESC;
                ESCAPE = false;
            }
            if (queue_height < CONFIG_QUEUE_MAX_LENGTH && queued_bytes < CONFIG_QUEUE_SIZE) {
              queued_bytes++;
              packet_queue[queue_cursor++] = sbyte;
              if (queue_cursor == CONFIG_QUEUE_SIZE) queue_cursor = 0;
            }
        }
    } else if (command == CMD_FREQUENCY) {
      if (sbyte == FESC) {
            ESCAPE = true;
        } else {
            if (ESCAPE) {
                if (sbyte == TFEND) sbyte = FEND;
                if (sbyte == TFESC) sbyte = FESC;
                ESCAPE = false;
            }
            if (frame_len < CMD_L) cmdbuf[frame_len++] = sbyte;
        }

        if (frame_len == 4) {
          uint32_t freq = (uint32_t)cmdbuf[0] << 24 | (uint32_t)cmdbuf[1] << 16 | (uint32_t)cmdbuf[2] << 8 | (uint32_t)cmdbuf[3];

          if (freq == 0) {
            kiss_indicate_frequency();
          } else {
            lora_freq = freq;
            if (op_mode == MODE_HOST) setFrequency();
            kiss_indicate_frequency();
          }
        }
    } else if (command == CMD_BANDWIDTH) {
      if (sbyte == FESC) {
            ESCAPE = true;
        } else {
            if (ESCAPE) {
                if (sbyte == TFEND) sbyte = FEND;
                if (sbyte == TFESC) sbyte = FESC;
                ESCAPE = false;
            }
            if (frame_len < CMD_L) cmdbuf[frame_len++] = sbyte;
        }

        if (frame_len == 4) {
          uint32_t bw = (uint32_t)cmdbuf[0] << 24 | (uint32_t)cmdbuf[1] << 16 | (uint32_t)cmdbuf[2] << 8 | (uint32_t)cmdbuf[3];

          if (bw == 0) {
            kiss_indicate_bandwidth();
          } else {
            lora_bw = bw;
            if (op_mode == MODE_HOST) setBandwidth();
            kiss_indicate_bandwidth();
          }
        }
    } else if (command == CMD_TXPOWER) {
      if (sbyte == 0xFF) {
        kiss_indicate_txpower();
      } else {
        int txp = sbyte;
        #if MODEM == SX1262
          #if HAS_LORA_PA
            if (txp > PA_MAX_OUTPUT) txp = PA_MAX_OUTPUT;
          #else
            if (txp > 22) txp = 22;
          #endif
        #elif MODEM == SX1280
          #if HAS_PA
            if (txp > 20) txp = 20;
          #else
            if (txp > 13) txp = 13;
          #endif
        #else
          if (txp > 17) txp = 17;
        #endif

        lora_txp = txp;
        if (op_mode == MODE_HOST) setTXPower();
        kiss_indicate_txpower();
      }
    } else if (command == CMD_SF) {
      if (sbyte == 0xFF) {
        kiss_indicate_spreadingfactor();
      } else {
        int sf = sbyte;
        if (sf < 5) sf = 5;
        if (sf > 12) sf = 12;

        lora_sf = sf;
        if (op_mode == MODE_HOST) setSpreadingFactor();
        kiss_indicate_spreadingfactor();
      }
    } else if (command == CMD_CR) {
      if (sbyte == 0xFF) {
        kiss_indicate_codingrate();
      } else {
        int cr = sbyte;
        if (cr < 5) cr = 5;
        if (cr > 8) cr = 8;

        lora_cr = cr;
        if (op_mode == MODE_HOST) setCodingRate();
        kiss_indicate_codingrate();
      }
    } else if (command == CMD_IMPLICIT) {
      set_implicit_length(sbyte);
      kiss_indicate_implicit_length();
    } else if (command == CMD_LEAVE) {
      if (sbyte == 0xFF) {
        display_unblank();
        cable_state   = CABLE_STATE_DISCONNECTED;
        current_rssi  = -292;
        last_rssi     = -292;
        last_rssi_raw = 0x00;
        last_snr_raw  = 0x80;
      }
    } else if (command == CMD_RADIO_STATE) {
      if (bt_state != BT_STATE_CONNECTED) {
        cable_state = CABLE_STATE_CONNECTED;
        display_unblank();
      }
      if (sbyte == 0xFF) {
        kiss_indicate_radiostate();
      } else if (sbyte == 0x00) {
        stopRadio();
        kiss_indicate_radiostate();
      } else if (sbyte == 0x01) {
        startRadio();
        kiss_indicate_radiostate();
      }
    } else if (command == CMD_ST_ALOCK) {
      if (sbyte == FESC) {
            ESCAPE = true;
        } else {
            if (ESCAPE) {
                if (sbyte == TFEND) sbyte = FEND;
                if (sbyte == TFESC) sbyte = FESC;
                ESCAPE = false;
            }
            if (frame_len < CMD_L) cmdbuf[frame_len++] = sbyte;
        }

        if (frame_len == 2) {
          uint16_t at = (uint16_t)cmdbuf[0] << 8 | (uint16_t)cmdbuf[1];

          if (at == 0) {
            st_airtime_limit = 0.0;
          } else {
            st_airtime_limit = (float)at/(100.0*100.0);
            if (st_airtime_limit >= 1.0) { st_airtime_limit = 0.0; }
          }
          kiss_indicate_st_alock();
        }
    } else if (command == CMD_LT_ALOCK) {
      if (sbyte == FESC) {
            ESCAPE = true;
        } else {
            if (ESCAPE) {
                if (sbyte == TFEND) sbyte = FEND;
                if (sbyte == TFESC) sbyte = FESC;
                ESCAPE = false;
            }
            if (frame_len < CMD_L) cmdbuf[frame_len++] = sbyte;
        }

        if (frame_len == 2) {
          uint16_t at = (uint16_t)cmdbuf[0] << 8 | (uint16_t)cmdbuf[1];

          if (at == 0) {
            lt_airtime_limit = 0.0;
          } else {
            lt_airtime_limit = (float)at/(100.0*100.0);
            if (lt_airtime_limit >= 1.0) { lt_airtime_limit = 0.0; }
          }
          kiss_indicate_lt_alock();
        }
    } else if (command == CMD_STAT_RX) {
      kiss_indicate_stat_rx();
    } else if (command == CMD_STAT_TX) {
      kiss_indicate_stat_tx();
    } else if (command == CMD_STAT_RSSI) {
      kiss_indicate_stat_rssi();
    } else if (command == CMD_RADIO_LOCK) {
      update_radio_lock();
      kiss_indicate_radio_lock();
    } else if (command == CMD_BLINK) {
      led_indicate_info(sbyte);
    } else if (command == CMD_RANDOM) {
      kiss_indicate_random(getRandom());
    } else if (command == CMD_DETECT) {
      if (sbyte == DETECT_REQ) {
        if (bt_state != BT_STATE_CONNECTED) cable_state = CABLE_STATE_CONNECTED;
        kiss_indicate_detect();
      }
    } else if (command == CMD_PROMISC) {
      if (sbyte == 0x01) {
        promisc_enable();
      } else if (sbyte == 0x00) {
        promisc_disable();
      }
      kiss_indicate_promisc();
    } else if (command == CMD_READY) {
      if (!queue_full()) {
        kiss_indicate_ready();
      } else {
        kiss_indicate_not_ready();
      }
    } else if (command == CMD_UNLOCK_ROM) {
      if (sbyte == ROM_UNLOCK_BYTE) {
        unlock_rom();
      }
    } else if (command == CMD_RESET) {
      if (sbyte == CMD_RESET_BYTE) {
        hard_reset();
      }
    } else if (command == CMD_ROM_READ) {
      kiss_dump_eeprom();
    } else if (command == CMD_CFG_READ) {
      kiss_dump_config();
    } else if (command == CMD_ROM_WRITE) {
      if (sbyte == FESC) {
            ESCAPE = true;
        } else {
            if (ESCAPE) {
                if (sbyte == TFEND) sbyte = FEND;
                if (sbyte == TFESC) sbyte = FESC;
                ESCAPE = false;
            }
            if (frame_len < CMD_L) cmdbuf[frame_len++] = sbyte;
        }

        if (frame_len == 2) {
          eeprom_write(cmdbuf[0], cmdbuf[1]);
        }
    } else if (command == CMD_FW_VERSION) {
      kiss_indicate_version();
    } else if (command == CMD_PLATFORM) {
      kiss_indicate_platform();
    } else if (command == CMD_MCU) {
      kiss_indicate_mcu();
    } else if (command == CMD_BOARD) {
      kiss_indicate_board();
    } else if (command == CMD_CONF_SAVE) {
      eeprom_conf_save();
    } else if (command == CMD_CONF_DELETE) {
      eeprom_conf_delete();
      #ifdef FIREWALL_MODE
        firewall_clear_app_marker();
      #endif
    } else if (command == CMD_FB_EXT) {
      #if HAS_DISPLAY == true
        if (sbyte == 0xFF) {
          kiss_indicate_fbstate();
        } else if (sbyte == 0x00) {
          ext_fb_disable();
          kiss_indicate_fbstate();
        } else if (sbyte == 0x01) {
          ext_fb_enable();
          kiss_indicate_fbstate();
        }
      #endif
    } else if (command == CMD_FB_WRITE) {
      if (sbyte == FESC) {
            ESCAPE = true;
        } else {
            if (ESCAPE) {
                if (sbyte == TFEND) sbyte = FEND;
                if (sbyte == TFESC) sbyte = FESC;
                ESCAPE = false;
            }
            if (frame_len < CMD_L) cmdbuf[frame_len++] = sbyte;
        }
        #if HAS_DISPLAY
          if (frame_len == 9) {
            uint8_t line = cmdbuf[0];
            if (line > 63) line = 63;
            int fb_o = line*8; 
            memcpy(fb+fb_o, cmdbuf+1, 8);
          }
        #endif
    } else if (command == CMD_FB_READ) {
      if (sbyte != 0x00) { kiss_indicate_fb(); }
    } else if (command == CMD_DISP_READ) {
      if (sbyte != 0x00) { kiss_indicate_disp(); }
    } else if (command == CMD_DEV_HASH) {
      #if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
        if (sbyte != 0x00) {
          kiss_indicate_device_hash();
        }
      #endif
    } else if (command == CMD_DEV_SIG) {
      #if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
        if (sbyte == FESC) {
              ESCAPE = true;
          } else {
              if (ESCAPE) {
                  if (sbyte == TFEND) sbyte = FEND;
                  if (sbyte == TFESC) sbyte = FESC;
                  ESCAPE = false;
              }
              if (frame_len < CMD_L) cmdbuf[frame_len++] = sbyte;
          }

          if (frame_len == DEV_SIG_LEN) {
            memcpy(dev_sig, cmdbuf, DEV_SIG_LEN);
            device_save_signature();
          }
      #endif
    } else if (command == CMD_FW_UPD) {
      if (sbyte == 0x01) {
        firmware_update_mode = true;
      } else {
        firmware_update_mode = false;
      }
    } else if (command == CMD_HASHES) {
      #if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
        if (sbyte == 0x01) {
          kiss_indicate_target_fw_hash();
        } else if (sbyte == 0x02) {
          kiss_indicate_fw_hash();
        } else if (sbyte == 0x03) {
          kiss_indicate_bootloader_hash();
        } else if (sbyte == 0x04) {
          kiss_indicate_partition_table_hash();
        }
      #endif
    } else if (command == CMD_FW_HASH) {
      #if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
        if (sbyte == FESC) {
              ESCAPE = true;
          } else {
              if (ESCAPE) {
                  if (sbyte == TFEND) sbyte = FEND;
                  if (sbyte == TFESC) sbyte = FESC;
                  ESCAPE = false;
              }
              if (frame_len < CMD_L) cmdbuf[frame_len++] = sbyte;
          }

          if (frame_len == DEV_HASH_LEN) {
            memcpy(dev_firmware_hash_target, cmdbuf, DEV_HASH_LEN);
            device_save_firmware_hash();
          }
      #endif
    } else if (command == CMD_WIFI_CHN) {
      #if HAS_WIFI
        if (sbyte > 0 && sbyte < 14) { eeprom_update(eeprom_addr(ADDR_CONF_WCHN), sbyte); }
      #endif
    } else if (command == CMD_WIFI_MODE) {
      #if HAS_WIFI
        if (sbyte == WR_WIFI_OFF || sbyte == WR_WIFI_STA || sbyte == WR_WIFI_AP) {
          wr_conf_save(sbyte);
          wifi_mode = sbyte;
          #ifdef FIREWALL_MODE
          // RTNode: WiFi runs only while the portal's WiFi setting is on.
          if (!firewall_state.wifi_enabled) { wifi_mode = WR_WIFI_OFF; }
          #endif
          wifi_remote_init();
        }
      #endif
    } else if (command == CMD_WIFI_SSID) {
      #if HAS_WIFI
        if (sbyte == FESC) { ESCAPE = true; }
        else {
          if (ESCAPE) {
            if (sbyte == TFEND) sbyte = FEND;
            if (sbyte == TFESC) sbyte = FESC;
            ESCAPE = false;
          }
          if (frame_len < CMD_L) cmdbuf[frame_len++] = sbyte;
        }

        if (sbyte == 0x00) {
          for (uint8_t i = 0; i<33; i++) {
            if (i<frame_len && i<32) { eeprom_update(config_addr(ADDR_CONF_SSID+i), cmdbuf[i]); }
            else                     { eeprom_update(config_addr(ADDR_CONF_SSID+i), 0x00); }
          }
        }
      #endif
    } else if (command == CMD_WIFI_PSK) {
      #if HAS_WIFI
        if (sbyte == FESC) { ESCAPE = true; }
        else {
          if (ESCAPE) {
            if (sbyte == TFEND) sbyte = FEND;
            if (sbyte == TFESC) sbyte = FESC;
            ESCAPE = false;
          }
          if (frame_len < CMD_L) cmdbuf[frame_len++] = sbyte;
        }

        if (sbyte == 0x00) {
          wifi_psk_save((const char*)cmdbuf, strnlen((const char*)cmdbuf, frame_len));
          EEPROM.commit();
        }
      #endif
    } else if (command == CMD_WIFI_IP) {
      #if HAS_WIFI
        if (sbyte == FESC) { ESCAPE = true; }
        else {
          if (ESCAPE) {
            if (sbyte == TFEND) sbyte = FEND;
            if (sbyte == TFESC) sbyte = FESC;
            ESCAPE = false;
          }
          if (frame_len < CMD_L) cmdbuf[frame_len++] = sbyte;
        }

        if (frame_len == 4) { for (uint8_t i = 0; i<4; i++) { eeprom_update(config_addr(ADDR_CONF_IP+i), cmdbuf[i]); } }
      #endif
    } else if (command == CMD_WIFI_NM) {
      #if HAS_WIFI
        if (sbyte == FESC) { ESCAPE = true; }
        else {
          if (ESCAPE) {
            if (sbyte == TFEND) sbyte = FEND;
            if (sbyte == TFESC) sbyte = FESC;
            ESCAPE = false;
          }
          if (frame_len < CMD_L) cmdbuf[frame_len++] = sbyte;
        }

        if (frame_len == 4) { for (uint8_t i = 0; i<4; i++) { eeprom_update(config_addr(ADDR_CONF_NM+i), cmdbuf[i]); } }
      #endif
    } else if (command == CMD_BT_CTRL) {
      #if HAS_BLUETOOTH || HAS_BLE
        if (sbyte == 0x00) {
          bt_stop();
          bt_conf_save(false);
        } else if (sbyte == 0x01) {
          bt_start();
          bt_conf_save(true);
        } else if (sbyte == 0x02) {
          if (bt_state == BT_STATE_OFF) {
            bt_start();
            bt_conf_save(true);
          }
          if (bt_state != BT_STATE_CONNECTED) {
            bt_enable_pairing();
          }
        }
      #endif
    } else if (command == CMD_BT_UNPAIR) {
      #if HAS_BLE
        if (sbyte == 0x01) { bt_debond_all(); }
      #endif
    } else if (command == CMD_DISP_INT) {
      #if HAS_DISPLAY
        if (sbyte == FESC) {
            ESCAPE = true;
        } else {
            if (ESCAPE) {
                if (sbyte == TFEND) sbyte = FEND;
                if (sbyte == TFESC) sbyte = FESC;
                ESCAPE = false;
            }
            display_intensity = sbyte;
            di_conf_save(display_intensity);
            display_unblank();
        }
      #endif
    } else if (command == CMD_DISP_ADDR) {
      #if HAS_DISPLAY
        if (sbyte == FESC) {
            ESCAPE = true;
        } else {
            if (ESCAPE) {
                if (sbyte == TFEND) sbyte = FEND;
                if (sbyte == TFESC) sbyte = FESC;
                ESCAPE = false;
            }
            display_addr = sbyte;
            da_conf_save(display_addr);
        }

      #endif
    } else if (command == CMD_DISP_BLNK) {
      #if HAS_DISPLAY
        if (sbyte == FESC) {
            ESCAPE = true;
        } else {
            if (ESCAPE) {
                if (sbyte == TFEND) sbyte = FEND;
                if (sbyte == TFESC) sbyte = FESC;
                ESCAPE = false;
            }
            db_conf_save(sbyte);
            display_unblank();
        }
      #endif
    } else if (command == CMD_DISP_ROT) {
      #if HAS_DISPLAY
        if (sbyte == FESC) {
            ESCAPE = true;
        } else {
            if (ESCAPE) {
                if (sbyte == TFEND) sbyte = FEND;
                if (sbyte == TFESC) sbyte = FESC;
                ESCAPE = false;
            }
            drot_conf_save(sbyte);
            display_unblank();
        }
      #endif
    } else if (command == CMD_DIS_IA) {
      if (sbyte == FESC) {
          ESCAPE = true;
      } else {
          if (ESCAPE) {
              if (sbyte == TFEND) sbyte = FEND;
              if (sbyte == TFESC) sbyte = FESC;
              ESCAPE = false;
          }
          dia_conf_save(sbyte);
      }
    } else if (command == CMD_DISP_RCND) {
      #if HAS_DISPLAY
        if (sbyte == FESC) {
            ESCAPE = true;
        } else {
            if (ESCAPE) {
                if (sbyte == TFEND) sbyte = FEND;
                if (sbyte == TFESC) sbyte = FESC;
                ESCAPE = false;
            }
            if (sbyte > 0x00) recondition_display = true;
        }
      #endif
    } else if (command == CMD_NP_INT) {
      #if HAS_NP
        if (sbyte == FESC) {
            ESCAPE = true;
        } else {
            if (ESCAPE) {
                if (sbyte == TFEND) sbyte = FEND;
                if (sbyte == TFESC) sbyte = FESC;
                ESCAPE = false;
            }
            sbyte;
            led_set_intensity(sbyte);
            np_int_conf_save(sbyte);
        }

      #endif
#ifdef FIREWALL_MODE
    } else if (command == CMD_STAMP_ASK) {
      // Answered on the first payload byte.
      if (frame_len == 0) {
        frame_len++;
        stamp_exchange_ask();
      }
    } else if (command == CMD_STAMP_GIVE) {
      if (sbyte == FESC) {
        ESCAPE = true;
      } else {
        if (ESCAPE) {
          if (sbyte == TFEND) sbyte = FEND;
          if (sbyte == TFESC) sbyte = FESC;
          ESCAPE = false;
        }
        if (frame_len < CMD_L) cmdbuf[frame_len++] = sbyte;
        if (frame_len == RNS::Stamps::Exchange::GIVE_SIZE) stamp_exchange_give();
      }
#endif
    }
  }
}

#if MCU_VARIANT == MCU_ESP32
  portMUX_TYPE update_lock = portMUX_INITIALIZER_UNLOCKED;
#endif

bool medium_free() {
  update_modem_status();
  if (avoid_interference && interference_detected) { return false; }
  return !dcd;
}

bool noise_floor_sampled = false;
int  noise_floor_sample  = 0;
int  noise_floor_buffer[NOISE_FLOOR_SAMPLES] = {0};
void update_noise_floor() {
  #if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
    if (!dcd) {
      #if BOARD_MODEL != BOARD_HELTEC32_V4
      if (!noise_floor_sampled || current_rssi < noise_floor + CSMA_INFR_THRESHOLD_DB) {
      #else
      if ((!noise_floor_sampled || current_rssi < noise_floor + CSMA_INFR_THRESHOLD_DB) || (noise_floor_sampled && (noise_floor < LNA_GD_THRSHLD && current_rssi <= LNA_GD_LIMIT))) {
      #endif
        #if HAS_LORA_LNA
          // Discard invalid samples due to gain variance
          // during LoRa LNA re-calibration
          if (current_rssi < noise_floor-LORA_LNA_GVT) { return; }
        #endif
        bool sum_noise_floor = false;
        noise_floor_buffer[noise_floor_sample] = current_rssi;
        noise_floor_sample = noise_floor_sample+1;
        if (noise_floor_sample >= NOISE_FLOOR_SAMPLES) {
          noise_floor_sample %= NOISE_FLOOR_SAMPLES;
          noise_floor_sampled = true;
          sum_noise_floor = true;
        }

        if (noise_floor_sampled && sum_noise_floor) {
          noise_floor = 0;
          for (int ni = 0; ni < NOISE_FLOOR_SAMPLES; ni++) { noise_floor += noise_floor_buffer[ni]; }
          noise_floor /= NOISE_FLOOR_SAMPLES;
        }
      }
    }
  #endif
}

#define LED_ID_TRIG 16
uint8_t led_id_filter = 0;
uint32_t interference_start = 0;
bool interference_persists = false;
void update_modem_status() {
  #if MCU_VARIANT == MCU_ESP32
    portENTER_CRITICAL(&update_lock);
  #elif MCU_VARIANT == MCU_NRF52
    portENTER_CRITICAL();
  #endif

  bool carrier_detected = LoRa->dcd();
  current_rssi = LoRa->currentRssi();
  last_status_update = millis();

  #if MCU_VARIANT == MCU_ESP32
    portEXIT_CRITICAL(&update_lock);
  #elif MCU_VARIANT == MCU_NRF52
    portEXIT_CRITICAL();
  #endif

  #if BOARD_MODEL == BOARD_HELTEC32_V4
    if (noise_floor > LNA_GD_THRSHLD)  { interference_detected = !carrier_detected && (current_rssi > (noise_floor+CSMA_INFR_THRESHOLD_DB)); }
    else                               { interference_detected = !carrier_detected && (current_rssi > LNA_GD_LIMIT); }
  #else
    interference_detected = !carrier_detected && (current_rssi > (noise_floor+CSMA_INFR_THRESHOLD_DB));
  #endif

  if (interference_detected) { if (led_id_filter < LED_ID_TRIG) { led_id_filter += 1; } }
  else                       { if (led_id_filter > 0) {led_id_filter -= 1; } }

  // Handle potential false interference detection due to
  // LNA recalibration, antenna swap, moving into new RF
  // environment or similar.
  if (interference_detected && current_rssi < CSMA_RFENV_RECAL_LIMIT_DB) {
    if (!interference_persists) { interference_persists = true; interference_start = millis(); }
    else {
      if (millis()-interference_start >= CSMA_RFENV_RECAL_MS) { noise_floor_sampled = false; interference_persists = false; }
    }
  } else { interference_persists = false; }

  if (carrier_detected) { dcd = true; } else { dcd = false; }

  dcd_led = dcd;
  if (dcd_led) { led_rx_on(); }
  else {
    if (interference_detected) {
      if (led_id_filter >= LED_ID_TRIG && noise_floor_sampled) { led_id_on(); }
    } else {
      if (airtime_lock) { led_indicate_airtime_lock(); }
      else              { led_rx_off(); led_id_off(); }
    }
  }
}

void check_modem_status() {
  #ifdef FIREWALL_MODE
    // While our own frame is on air the RSSI and carrier readings are of
    // that frame, and would poison the noise floor and channel statistics;
    // during the check before a send the radio isn't receiving.
    if (lora_tx_busy() || lora_cad_running()) { return; }
  #endif
  if (millis()-last_status_update >= status_interval_ms) {
    update_modem_status();
    update_noise_floor();

    #if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
      if (dcd) {
        util_samples[dcd_sample >> 3] |=  (1 << (dcd_sample & 7));
      } else {
        util_samples[dcd_sample >> 3] &= ~(1 << (dcd_sample & 7));
      }
      dcd_sample = (dcd_sample+1)%DCD_SAMPLES;
      if (dcd_sample % UTIL_UPDATE_INTERVAL == 0) {
        int util_count = 0;
        for (int ui = 0; ui < DCD_BITFIELD_SIZE; ui++) {
          uint8_t b = util_samples[ui];
          while (b) { util_count += (b & 1); b >>= 1; }
        }
        local_channel_util = (float)util_count / (float)DCD_SAMPLES;
        total_channel_util = local_channel_util + airtime;
        if (total_channel_util > 1.0) total_channel_util = 1.0;

        int16_t cb = current_airtime_bin();
        uint16_t nb = cb+1; if (nb == AIRTIME_BINS) { nb = 0; }
        if (total_channel_util > longterm_bins[cb]) longterm_bins[cb] = total_channel_util;
        longterm_bins[nb] = 0.0;

        update_airtime();
      }
    #endif
  }
}

void validate_status() {
  #if MCU_VARIANT == MCU_1284P
      uint8_t boot_flags = OPTIBOOT_MCUSR;
      uint8_t F_POR = PORF;
      uint8_t F_BOR = BORF;
      uint8_t F_WDR = WDRF;
  #elif MCU_VARIANT == MCU_2560
      uint8_t boot_flags = OPTIBOOT_MCUSR;
      if (boot_flags == 0x00) boot_flags = 0x03;
      uint8_t F_POR = PORF;
      uint8_t F_BOR = BORF;
      uint8_t F_WDR = WDRF;
  #elif MCU_VARIANT == MCU_ESP32
      // TODO: Get ESP32 boot flags
      uint8_t boot_flags = 0x02;
      uint8_t F_POR = 0x00;
      uint8_t F_BOR = 0x00;
      uint8_t F_WDR = 0x01;
  #elif MCU_VARIANT == MCU_NRF52
      // TODO: Get NRF52 boot flags
      uint8_t boot_flags = 0x02;
      uint8_t F_POR = 0x00;
      uint8_t F_BOR = 0x00;
      uint8_t F_WDR = 0x01;
  #endif

  if (hw_ready || device_init_done) {
    hw_ready = false;
    Serial.write("Error, invalid hardware check state\r\n");
    #if HAS_DISPLAY
      if (disp_ready) {
        device_init_done = true;
        update_display();
      }
    #endif
    led_indicate_boot_error();
  }

  if (boot_flags & (1<<F_POR)) {
    boot_vector = START_FROM_POWERON;
  } else if (boot_flags & (1<<F_BOR)) {
    boot_vector = START_FROM_BROWNOUT;
  } else if (boot_flags & (1<<F_WDR)) {
    boot_vector = START_FROM_BOOTLOADER;
  } else {
      Serial.write("Error, indeterminate boot vector\r\n");
      #if HAS_DISPLAY
        if (disp_ready) {
          device_init_done = true;
          update_display();
        }
      #endif
      led_indicate_boot_error();
  }

  if (boot_vector == START_FROM_BOOTLOADER || boot_vector == START_FROM_POWERON) {
#ifdef FIREWALL_MODE
    // Firewall Mode: bypass EEPROM provisioning checks.
    // We don't need rnodeconf provisioning — LoRa config comes from
    // the web portal / EEPROM config area instead.
    if (modem_installed) {
      hw_ready = true;
      eeprom_ok = true;
      device_init_done = true;
      #if BOARD_MODEL == BOARD_HELTEC32_V4 || BOARD_MODEL == BOARD_HELTEC32_V3
        model = MODEL_C8;
      #endif
      Serial.write("[RTNode] Provisioning check bypassed, modem installed\r\n");

      // Load LoRa config from EEPROM (written by config portal)
      if (eeprom_have_conf()) {
        eeprom_conf_load();
        Serial.write("[RTNode] Loaded LoRa config from EEPROM\r\n");
      } else {
        // Use sensible defaults if no config saved yet
        lora_freq = 914875000;
        lora_bw   = 125000;
        lora_sf   = 10;
        lora_cr   = 5;
        lora_txp  = 28;
        Serial.write("[RTNode] No LoRa config in EEPROM, using defaults\r\n");
      }
#if defined(RTNODE_BENCH) && defined(RTNODE_BENCH_TXP)
      // Bench build only: cap transmit power so load tests stay on the bench.
      if (lora_txp > RTNODE_BENCH_TXP) {
        Serial.printf("[BENCH] overrides: txp %d capped to %d (saved settings untouched)\r\n",
                      (int)lora_txp, (int)RTNODE_BENCH_TXP);
        lora_txp = RTNODE_BENCH_TXP;
      }
#endif
      // Always log the active channel config so tests/diagnostics can verify it
      Serial.printf("[RTNode] LoRa: freq=%lu bw=%lu sf=%u cr=%u txp=%u\r\n",
          (unsigned long)lora_freq, (unsigned long)lora_bw,
          (unsigned)lora_sf, (unsigned)lora_cr, (unsigned)lora_txp);

      op_mode = MODE_TNC;
      // In FIREWALL_MODE (US915) there are no duty-cycle regulations;
      // disable interference avoidance so CSMA does not block TX due to
      // ambient non-LoRa RF energy on the 914 MHz band.
      avoid_interference = false;
      startRadio();
    } else {
      hw_ready = false;
      Serial.write("[RTNode] No radio module found\r\n");
      #if HAS_DISPLAY
        if (disp_ready) {
          device_init_done = true;
          update_display();
        }
      #endif
    }
#else
    if (eeprom_lock_set()) {
      if (eeprom_product_valid() && eeprom_model_valid() && eeprom_hwrev_valid()) {
        if (eeprom_checksum_valid()) {
          eeprom_ok = true;
          if (modem_installed) {
            #if PLATFORM == PLATFORM_ESP32 || PLATFORM == PLATFORM_NRF52
              if (device_init()) {
                hw_ready = true;
              } else {
                hw_ready = false;
              }
            #else
              hw_ready = true;
            #endif
          } else {
            hw_ready = false;
            Serial.write("No radio module found\r\n");
            #if HAS_DISPLAY
              if (disp_ready) {
                device_init_done = true;
                update_display();
              }
            #endif
          }
          
          if (hw_ready && eeprom_have_conf()) {
            eeprom_conf_load();
            op_mode = MODE_TNC;
            startRadio();
          }
        } else {
          hw_ready = false;
          Serial.write("Invalid EEPROM checksum\r\n");
          #if HAS_DISPLAY
            if (disp_ready) {
              device_init_done = true;
              update_display();
            }
          #endif
        }
      } else {
        hw_ready = false;
        Serial.write("Invalid EEPROM configuration\r\n");
        #if HAS_DISPLAY
          if (disp_ready) {
            device_init_done = true;
            update_display();
          }
        #endif
      }
    } else {
      hw_ready = false;
      Serial.write("Device unprovisioned, no device configuration found in EEPROM\r\n");
      #if HAS_DISPLAY
        if (disp_ready) {
          device_init_done = true;
          update_display();
        }
      #endif
    }
#endif // FIREWALL_MODE
  } else {
    hw_ready = false;
    Serial.write("Error, incorrect boot vector\r\n");
    #if HAS_DISPLAY
      if (disp_ready) {
        device_init_done = true;
        update_display();
      }
    #endif
    led_indicate_boot_error();
  }
}

#if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
  void update_csma_parameters() {
    int airtime_pct = (int)(airtime*100);
    int new_cw_band = cw_band;

    if (airtime_pct <= CSMA_BAND_1_MAX_AIRTIME) { new_cw_band = 1; }
    else {
      int at = airtime_pct + CSMA_BAND_1_MAX_AIRTIME;
      new_cw_band = map(at, CSMA_BAND_1_MAX_AIRTIME, CSMA_BAND_N_MIN_AIRTIME, 2, CSMA_CW_BANDS);
    }

    if (new_cw_band > CSMA_CW_BANDS) { new_cw_band = CSMA_CW_BANDS; }
    if (new_cw_band != cw_band) { 
      cw_band = (uint8_t)(new_cw_band);
      cw_min  = (cw_band-1) * CSMA_CW_PER_BAND_WINDOWS;
      cw_max  = (cw_band) * CSMA_CW_PER_BAND_WINDOWS - 1;
      kiss_indicate_csma_stats();
    }
  }
#endif

static uint32_t _tx_blocked_last_log = 0;
void tx_queue_handler() {
  #ifdef FIREWALL_MODE
    if (lora_tx_busy()) { return; }  // one frame on air at a time; TxDone ends it
    if (lora_cad_running()) { return; }  // the check before a send decides
  #endif
  if (!airtime_lock && queue_height > 0) {
    if (csma_cw == -1) {
      csma_cw = random(cw_min, cw_max);
      cw_wait_target = csma_cw * csma_slot_ms;
    }

    if (difs_wait_start == -1) {                                                  // DIFS wait not yet started
      if (medium_free()) { difs_wait_start = millis(); return; }                  // Set DIFS wait start time
      else               {
        uint32_t _now = millis();
        if (_now - _tx_blocked_last_log >= 2000) {
          _tx_blocked_last_log = _now;
          VERBOSEF("[LoRa] TX BLOCKED: dcd=%d avoidint=%d interference=%d rssi=%d noise=%d",
              (int)dcd, (int)avoid_interference, (int)interference_detected,
              (int)current_rssi, (int)noise_floor);
        }
        return; } }                                                               // Medium not yet free, continue waiting
    
    else {                                                                        // We are waiting for DIFS or CW to pass
      if (!medium_free()) { difs_wait_start = -1; cw_wait_start = -1; return; }   // Medium became occupied while in DIFS wait, restart waiting when free again
      else {                                                                      // Medium is free, so continue waiting
        if (millis() < difs_wait_start+difs_ms) { return; }                       // DIFS has not yet passed, continue waiting
        else {                                                                    // DIFS has passed, and we are now in CW wait
          if (cw_wait_start == -1) { cw_wait_start = millis(); return; }          // If we haven't started counting CW wait time, do it from now
          else {                                                                  // If we are already counting CW wait time, add it to the counter
            cw_wait_passed += millis()-cw_wait_start; cw_wait_start   = millis();
            if (cw_wait_passed < cw_wait_target) { return; }                      // Contention window wait time has not yet passed, continue waiting
            else {                                                                // Wait time has passed, flush the queue
              #ifdef FIREWALL_MODE
                #if MODEM == SX1262
                  // A last look at the channel (RETICULUM_BEHAVIOUR.md §9):
                  // lora_cad_service() sends or waits again on its result.
                  lora_cad_start();
                  return;
                #else
                  lora_tx_start_queued();  // one packet; CSMA runs again for the next
                #endif
              #else
              bool should_flush = !lora_limit_rate && !lora_guard_rate;
              if (should_flush) { flush_queue(); } else { pop_queue(); }
              #endif
              // cw_wait_start is reset too. Left at this send's time, the next
              // packet's contention window counted from here, was already over
              // once DIFS passed, and the node sent with no random wait, at the
              // same moment as any other node waiting for the channel.
              cw_wait_passed = 0; csma_cw = -1; difs_wait_start = -1; cw_wait_start = -1; }
          }
        }
      }
    }
  }
}

void work_while_waiting() { loop(); }

void loop() {
  res::loop_begin();

#if MCU_VARIANT == MCU_ESP32
  // Yield to FreeRTOS scheduler to prevent task WDT timeouts
  // during long-running packet processing loops
  yield();
#endif

#ifdef HAS_RNS
  // CBA
  if (reticulum) {
	  // updateBitrate() sets lora_bitrate, 0 while the radio is offline.
	  if (lora_interface_impl && lora_interface.bitrate() != lora_bitrate) {
		  lora_interface_impl->bitrate(lora_bitrate);
	  }
	  res::Timed res_jobs(res::JOBS);
	  reticulum.loop();
  }

#ifdef FIREWALL_MODE
  // Periodic interface-discovery announcer (Reticulum manual §Interfaces).
  // No-op until Reticulum is up and the user has enabled "Advertise Device".
  if (reticulum) {
    advertise_loop();
  }
#ifdef RTNODE_BLE
  if (reticulum) {
    res::Timed res_ble(res::BLE);
    ble::loop();
  }
  // For the display; Bluetooth runs with WiFi off too (LoRa-only repeater).
  firewall_state.ble_peers = firewall_state.ble_running ? ble::connected_peers() : 0;
#endif
  ethernet_usb::loop();
  firewall_state.eth_up = ethernet_usb::has_address();
#endif

#ifdef FIREWALL_MODE
  // ── Clear bootloop counter once we reach a stable loop iteration ──────────
  if (bootloop_magic == BOOTLOOP_MAGIC) {
    bootloop_magic = 0;
    bootloop_count = 0;
    Serial.println("[RTNode] Boot stable — bootloop counter cleared");
  }

  // ── Heap + WiFi watchdog ───────────────────────────────────────────────────
  // Monitor heap and WiFi health. Auto-reboot on critical conditions:
  //  1) Internal heap drops below 20KB (WiFi needs ~16KB for RX buffers)
  //  2) WiFi down for >15s after having been connected (unrecoverable)
  {
    static bool     _wifi_watchdog_armed  = false;  // armed once WiFi first connects
    static uint32_t _wifi_lost_at         = 0;      // millis() when WiFi first lost
    static const uint32_t WIFI_GRACE_MS   = 15000;  // 15s grace before reboot
    static const uint32_t HEAP_PRESSURE   = 28000;  // proactive cleanup before WiFi buffers starve
    static const uint32_t HEAP_SEVERE     = 24000;  // trim path tables before restart threshold
    static const uint32_t HEAP_CRITICAL   = 20000;  // 20KB minimum internal heap
    static const uint32_t HEAP_RECOVERY   = 34000;  // hysteresis before restoring normal caps
    static uint8_t  _heap_pressure_stage  = HEAP_STAGE_NONE;

    // ── Heap pressure check (runs always) ─────────────────────────────────
    uint32_t free_heap = ESP.getFreeHeap();
    if (_heap_pressure_stage == HEAP_STAGE_NONE && free_heap < HEAP_PRESSURE) {
      Serial.printf("\r\n[WATCHDOG] HEAP PRESSURE: %u < %u — shedding announce/cache state\r\n",
                    free_heap, HEAP_PRESSURE);
      apply_heap_relief(HEAP_STAGE_SHED);
      RNS::Transport::dump_stats();
      _heap_pressure_stage = HEAP_STAGE_SHED;
      free_heap = ESP.getFreeHeap();
      Serial.printf("[WATCHDOG] Heap after shedding: %u\r\n", free_heap);
    }

    if (_heap_pressure_stage < HEAP_STAGE_TRIM && free_heap < HEAP_SEVERE) {
      Serial.printf("[WATCHDOG] HEAP SEVERE: %u < %u — trimming path-table caps\r\n",
                    free_heap, HEAP_SEVERE);
      apply_heap_relief(HEAP_STAGE_TRIM);
      _heap_pressure_stage = HEAP_STAGE_TRIM;
      free_heap = ESP.getFreeHeap();
      Serial.printf("[WATCHDOG] Heap after trim: %u (path caps %u/%u)\r\n",
                    free_heap,
                    RNS::Transport::path_table_maxsize(),
                    RNS::Transport::path_table_maxpersist());
    }

    if (free_heap < HEAP_CRITICAL) {
      apply_heap_relief(_heap_pressure_stage >= HEAP_STAGE_TRIM
                          ? HEAP_STAGE_TRIM
                          : HEAP_STAGE_SHED);
      free_heap = ESP.getFreeHeap();

      if (free_heap >= HEAP_CRITICAL) {
        Serial.printf("[WATCHDOG] Heap recovered to %u after emergency relief\r\n", free_heap);
      } else {
        capture_reset_report(RESET_CAUSE_HEAP_WATCHDOG, _heap_pressure_stage, free_heap, (int32_t)WiFi.status());
      Serial.printf("\r\n[WATCHDOG] CRITICAL: Free heap %u < %u — REBOOTING\r\n",
                    free_heap, HEAP_CRITICAL);
      Serial.printf("[WATCHDOG] Min free: %u  Max alloc: %u\r\n",
                    ESP.getMinFreeHeap(), ESP.getMaxAllocHeap());
      Serial.flush();
      delay(100);
      ESP.restart();
      }
    } else if (_heap_pressure_stage != HEAP_STAGE_NONE && free_heap > HEAP_RECOVERY) {
      restore_path_caps_if_needed();
      Serial.printf("[WATCHDOG] Heap recovered: %u > %u — restored steady-state caps\r\n",
                    free_heap, HEAP_RECOVERY);
      _heap_pressure_stage = HEAP_STAGE_NONE;
    }

    // ── Periodic report (every 30s) ───────────────────────────────────────
    {
      static uint32_t _last_periodic_report = 0;
      if (millis() - _last_periodic_report >= 30000) {
        _last_periodic_report = millis();
        uint32_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        Serial.printf("[HEAP] free=%u min=%u max_alloc=%u psram=%u\r\n",
                      free_heap, ESP.getMinFreeHeap(), ESP.getMaxAllocHeap(), psram_free);
        RNS::Transport::dump_whitelists();
      }
    }

    bool wifi_now = wifi_is_connected();
    // While the cable is up with an address, a WiFi loss restarts nothing:
    // the backbones may be on the cable, and a restart would drop them. WiFi
    // keeps trying to rejoin on its own (wifi_update_status()). The watchdog
    // acts only when WiFi is the node's only network (USB_ETHERNET_PLAN.md).
    bool wired_now = ethernet_usb::has_address();

    // Arm the watchdog once WiFi has been up at least once
    if (!_wifi_watchdog_armed && wifi_now) {
      _wifi_watchdog_armed = true;
      _wifi_lost_at = 0;
    }

    if (_wifi_watchdog_armed && !wifi_now && !wired_now) {
      if (_wifi_lost_at == 0) {
        _wifi_lost_at = millis();
        Serial.printf("\r\n[WATCHDOG] WiFi lost at %lu ms (grace %lu ms)\r\n",
                      _wifi_lost_at, WIFI_GRACE_MS);
        Serial.printf("[WATCHDOG] WiFi.status()=%d heap=%u min_heap=%u\r\n",
                      (int)WiFi.status(), free_heap, ESP.getMinFreeHeap());
        Serial.flush();
      }
      // Check if grace period expired — unrecoverable, reboot
      if ((millis() - _wifi_lost_at) >= WIFI_GRACE_MS) {
        capture_reset_report(RESET_CAUSE_WIFI_WATCHDOG, _heap_pressure_stage, ESP.getFreeHeap(), (int32_t)WiFi.status());
        Serial.printf("\r\n[WATCHDOG] WiFi down %lu ms — REBOOTING\r\n",
                      millis() - _wifi_lost_at);
        Serial.printf("[WATCHDOG] WiFi.status()=%d heap=%u\r\n",
                      (int)WiFi.status(), ESP.getFreeHeap());
        Serial.printf("[WATCHDOG] Bridged: L→T=%lu T→L=%lu\r\n",
                      firewall_state.packets_bridged_lora_to_tcp,
                      firewall_state.packets_bridged_tcp_to_lora);
        Serial.flush();
        delay(100);
        ESP.restart();
      }
    } else if (_wifi_watchdog_armed && wifi_now && _wifi_lost_at != 0) {
      // WiFi recovered within grace period
      Serial.printf("[WATCHDOG] WiFi back after %lu ms\r\n", millis() - _wifi_lost_at);
      _wifi_lost_at = 0;
    } else if (_wifi_watchdog_armed && wired_now && _wifi_lost_at != 0) {
      ethernet_usb::log_line("[WATCHDOG] WiFi still down, but the cable is up: no restart");
      _wifi_lost_at = 0;
    }
  }

  // Firewall Mode: poll TCP interfaces for incoming data
  if (firewall_state.wifi_enabled || firewall_state.eth_running) {
    // Start TCP interfaces once the network (WiFi or the cable) is up
    if (network_is_up()) {
      bool started_backbone = false;
      for (size_t slot = 0; slot < FIREWALL_BACKBONE_SLOTS; slot++) {
        if (tcp_interface_ptrs[slot] && !tcp_interface_ptrs[slot]->isStarted()) {
          tcp_interface_ptrs[slot]->start();
          started_backbone = true;
        }
      }
      if (started_backbone) {
        Serial.println("[Firewall] network up, TCP backbones started");
      }
      if (local_tcp_interface_ptr && !local_tcp_interface_ptr->isStarted()) {
        local_tcp_interface_ptr->start();
        Serial.println("[Firewall] network up, local TCP server started");
      }
    }
    for (size_t slot = 0; slot < FIREWALL_BACKBONE_SLOTS; slot++) {
      firewall_state.backbones[slot].connected = false;
      if (tcp_interface_ptrs[slot]) {
        tcp_interface_ptrs[slot]->loop();
        firewall_state.backbones[slot].connected = tcp_interface_ptrs[slot]->isConnected();
      }
    }
    if (local_tcp_interface_ptr) {
      local_tcp_interface_ptr->loop();
    }
    firewall_state.ap_tcp_connected  = (local_tcp_interface_ptr && local_tcp_interface_ptr->isConnected());
    firewall_state.wifi_connected    = wifi_is_connected();
  }

#endif

#endif

  if (radio_online) {
    // Poll for deferred DIO0 interrupt (SPI work moved out of ISR)
    LoRa->pollDio0();
    #ifdef FIREWALL_MODE
      lora_tx_service();
      lora_cad_service();
    #endif

    #if MCU_VARIANT == MCU_ESP32
      modem_packet_t *modem_packet = NULL;
      if(modem_packet_queue && xQueueReceive(modem_packet_queue, &modem_packet, 0) == pdTRUE && modem_packet) {
        last_rssi      = modem_packet->rssi;
        last_snr_raw   = modem_packet->snr_raw;

        kiss_indicate_stat_rssi();
        kiss_indicate_stat_snr();
        // From the queued copy, not through pbuf: pbuf may hold the first
        // half of a split packet still arriving, and copying this packet
        // over it corrupted that packet's head.
        kiss_write_packet(modem_packet->data, modem_packet->len);
        modem_packet_free(modem_packet);
        modem_packet = NULL;
      }

      airtime_lock = false;
      if (st_airtime_limit != 0.0 && airtime >= st_airtime_limit) airtime_lock = true;
      if (lt_airtime_limit != 0.0 && longterm_airtime >= lt_airtime_limit) airtime_lock = true;

    #elif MCU_VARIANT == MCU_NRF52
      modem_packet_t *modem_packet = NULL;
      if(modem_packet_queue && xQueueReceive(modem_packet_queue, &modem_packet, 0) == pdTRUE && modem_packet) {
        portENTER_CRITICAL();
        last_rssi = LoRa->packetRssi();
        last_snr_raw = LoRa->packetSnrRaw();
        portEXIT_CRITICAL();
        kiss_indicate_stat_rssi();
        kiss_indicate_stat_snr();
        kiss_write_packet(modem_packet->data, modem_packet->len);
        modem_packet_free(modem_packet);
        modem_packet = NULL;
      }

      airtime_lock = false;
      if (st_airtime_limit != 0.0 && airtime >= st_airtime_limit) airtime_lock = true;
      if (lt_airtime_limit != 0.0 && longterm_airtime >= lt_airtime_limit) airtime_lock = true;

    #endif

    tx_queue_handler();
    check_modem_status();
  
  } else {
    if (hw_ready) {
      if (console_active) {
        #if HAS_CONSOLE
          console_loop();
        #endif
      } else {
        led_indicate_standby();
      }
    } else {

      led_indicate_not_ready();
      stopRadio();
    }
  }

  #if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
      buffer_serial();
      if (!fifo_isempty(&serialFIFO)) serial_poll();
  #else
    if (!fifo_isempty_locked(&serialFIFO)) serial_poll();
  #endif

  #if HAS_DISPLAY
    if (disp_ready && !display_updating) {
      res::Timed res_display(res::SCREEN);
      update_display();
    }
  #endif

  // LED solid when operational on V3/V4 boards (yield to fast blink during white screen).
  // In FIREWALL_MODE the OLED is the status indicator — keep the LED off.
  #if (BOARD_MODEL == BOARD_HELTEC32_V4 || BOARD_MODEL == BOARD_HELTEC32_V3) && !defined(FIREWALL_MODE)
    if (radio_online && !display_lock_white) {
      headless_led_solid();
    }
  #endif

  #if HAS_PMU
    if (pmu_ready) update_pmu();
  #endif

  #if HAS_BLUETOOTH || HAS_BLE == true
    if (!console_active && bt_ready) update_bt();
  #endif

  #if HAS_WIFI
    if (wifi_initialized) update_wifi();
    #ifdef FIREWALL_MODE
    // Late-start mDNS once WiFi finishes its asynchronous association, or
    // the cable has an address. The function early-exits if already running
    // or neither is up, so calling it every loop iteration is cheap.
    if (!mdns_service::is_running() && firewall_state.mdns_enabled &&
        ((wifi_is_connected() && firewall_state.wifi_enabled) || ethernet_usb::has_address())) {
      uint16_t advert_port = firewall_state.ap_tcp_enabled ? firewall_state.ap_tcp_port : 0;
      mdns_service::start_sta_auto(firewall_state.mdns_hostname, advert_port);
    }
    #endif
  #endif

  #if HAS_INPUT
    input_read();
  #endif

  // Feed WDT
#if MCU_VARIANT == MCU_ESP32
  esp_task_wdt_reset();
#elif MCU_VARIANT == MCU_NRF52
  NRF_WDT->RR[0] = WDT_RR_RR_Reload;
#endif

  if (memory_low) {
    #if PLATFORM == PLATFORM_ESP32
      if (esp_get_free_heap_size() < 8192) {
        kiss_indicate_error(ERROR_MEMORY_LOW); memory_low = false;
      } else {
        memory_low = false;
      }
    #else
      kiss_indicate_error(ERROR_MEMORY_LOW); memory_low = false;
    #endif
  }

  res::loop_end();
}

void sleep_now() {
  #if HAS_SLEEP == true
    stopRadio(); // TODO: Check this on all platforms
    #if PLATFORM == PLATFORM_ESP32
      #if BOARD_MODEL == BOARD_T3S3 || BOARD_MODEL == BOARD_XIAO_S3
        #if HAS_DISPLAY
          display_intensity = 0;
          update_display(true);
        #endif
      #endif
      #if BOARD_MODEL == BOARD_HELTEC32_V4
          headless_led_off();
          headless_led_detach_pwm();
          #if defined(HELTEC_V4_R8)
          if (!heltec_v4_r8())   // on an R8, GPIO46 is the LED
          #endif
          digitalWrite(LORA_PA_CPS, LOW);
          if (lora_pa_model == LORA_PA_KCT8103L) {
            // V4.3 KCT8103L: drop CTX so the FEM is in a known low state.
            digitalWrite(LORA_PA_CTX, LOW);
          }
          digitalWrite(LORA_PA_CSD, LOW);
          digitalWrite(LORA_PA_PWR_EN, LOW);
          digitalWrite(Vext, HIGH);
      #endif
      #if PIN_DISP_SLEEP >= 0
        pinMode(PIN_DISP_SLEEP, OUTPUT);
        digitalWrite(PIN_DISP_SLEEP, DISP_SLEEP_LEVEL);
      #endif
      #if HAS_BLUETOOTH
        if (bt_state == BT_STATE_CONNECTED) {
          bt_stop();
          delay(100);
        }
      #endif
      esp_sleep_enable_ext0_wakeup(PIN_WAKEUP, WAKEUP_LEVEL);
      esp_deep_sleep_start();
    #elif PLATFORM == PLATFORM_NRF52
      #if BOARD_MODEL == BOARD_HELTEC_T114
        npset(0,0,0);
        digitalWrite(PIN_VEXT_EN, LOW);
        digitalWrite(PIN_T114_TFT_BLGT, HIGH);
        digitalWrite(PIN_T114_TFT_EN, HIGH);
      #elif BOARD_MODEL == BOARD_TECHO
        for (uint8_t i = display_intensity; i > 0; i--) { analogWrite(pin_backlight, i-1); delay(1); }
        epd_black(true); delay(300); epd_black(true); delay(300); epd_black(false);
        delay(2000);
        analogWrite(PIN_VEXT_EN, 0);
        delay(100);
      #endif
      sd_power_gpregret_set(0, 0x6d);
      nrf_gpio_cfg_sense_input(pin_btn_usr1, NRF_GPIO_PIN_PULLUP, NRF_GPIO_PIN_SENSE_LOW);
      NRF_POWER->SYSTEMOFF = 1;
    #endif
  #endif
}

void button_event(uint8_t event, unsigned long duration) {
  #if MCU_VARIANT == MCU_ESP32 || MCU_VARIANT == MCU_NRF52
    if (display_blanked) {
      display_unblank();
    } else {
      #ifdef FIREWALL_MODE
      // Firewall Mode button mapping:
      //   >5s  = reboot into config mode (clean restart)
      //   >700ms = sleep
      //   short = display unblank
      if (duration > 5000) {
        Serial.println("[RTNode] Button hold >5s — rebooting into config mode");
        firewall_config_request = FIREWALL_CONFIG_MAGIC;
        delay(100);
        ESP.restart();
      } else if (duration > 700) {
        #if HAS_SLEEP
          sleep_now();
        #endif
      } else {
        display_unblank();
      }
      #else
      // Standard RNode button mapping
      if (duration > 10000) {
        #if HAS_CONSOLE
          #if HAS_BLUETOOTH || HAS_BLE
            bt_stop();
          #endif
          console_active = true;
          console_start();
        #endif
      } else if (duration > 5000) {
        #if HAS_BLUETOOTH || HAS_BLE
          if (bt_state != BT_STATE_CONNECTED) { bt_enable_pairing(); }
        #endif
      } else if (duration > 700) {
        #if HAS_SLEEP
          sleep_now();
        #endif
      } else {
        #if HAS_BLUETOOTH || HAS_BLE
        if (bt_state != BT_STATE_CONNECTED) {
          if (bt_state == BT_STATE_OFF) {
            bt_start();
            bt_conf_save(true);
          } else {
            bt_stop();
            bt_conf_save(false);
          }
        }
        #endif
      }
      #endif // FIREWALL_MODE
    }
  #endif
}

volatile bool serial_polling = false;
void serial_poll() {
  serial_polling = true;

  #if MCU_VARIANT != MCU_ESP32 && MCU_VARIANT != MCU_NRF52
  while (!fifo_isempty_locked(&serialFIFO)) {
  #else
  while (!fifo_isempty(&serialFIFO)) {
  #endif
    char sbyte = fifo_pop(&serialFIFO);
    serial_callback(sbyte);
  }

  serial_polling = false;
}

#if MCU_VARIANT != MCU_ESP32
  #define MAX_CYCLES 20
#else
  #define MAX_CYCLES 10
#endif
void buffer_serial() {
  if (!serial_buffering) {
    serial_buffering = true;

    uint8_t c = 0;

    #if HAS_BLUETOOTH || HAS_BLE == true
    while (
      c < MAX_CYCLES &&
      #if HAS_WIFI
      ( (bt_state != BT_STATE_CONNECTED && Serial.available()) || (bt_state == BT_STATE_CONNECTED && SerialBT.available()) || (wr_state >= WR_STATE_ON && wifi_remote_available()) )
      #else
      ( (bt_state != BT_STATE_CONNECTED && Serial.available()) || (bt_state == BT_STATE_CONNECTED && SerialBT.available()) )
      #endif
      )
    #else
    while (c < MAX_CYCLES && Serial.available())
    #endif
    {
      c++;

      #if MCU_VARIANT != MCU_ESP32 && MCU_VARIANT != MCU_NRF52
        if (!fifo_isfull_locked(&serialFIFO)) { fifo_push_locked(&serialFIFO, Serial.read()); }
      #elif HAS_BLUETOOTH || HAS_BLE == true || HAS_WIFI
        #if HAS_BLUETOOTH || HAS_BLE == true
        if      (bt_state == BT_STATE_CONNECTED) { if (!fifo_isfull(&serialFIFO)) { fifo_push(&serialFIFO, SerialBT.read()); } }
        #if HAS_WIFI
        else if (wifi_host_is_connected())       { if (!fifo_isfull(&serialFIFO)) { fifo_push(&serialFIFO, wifi_remote_read()); } }
        #endif
        else                                     { if (!fifo_isfull(&serialFIFO)) { fifo_push(&serialFIFO, Serial.read()); } }
        #elif HAS_WIFI
        if      (wifi_host_is_connected())       { if (!fifo_isfull(&serialFIFO)) { fifo_push(&serialFIFO, wifi_remote_read()); } }
        else                                     { if (!fifo_isfull(&serialFIFO)) { fifo_push(&serialFIFO, Serial.read()); } }
        #endif
      #else
        if (!fifo_isfull(&serialFIFO)) { fifo_push(&serialFIFO, Serial.read()); }
      #endif
    }

    serial_buffering = false;
  }
}

void serial_interrupt_init() {
  #if MCU_VARIANT == MCU_1284P
      TCCR3A = 0;
      TCCR3B = _BV(CS10) |
               _BV(WGM33)|
               _BV(WGM32);

      // Buffer incoming frames every 1ms
      ICR3 = 16000;
      TIMSK3 = _BV(ICIE3);

  #elif MCU_VARIANT == MCU_2560
      // TODO: This should probably be updated for
      // atmega2560 support. Might be source of
      // reported issues from snh.
      TCCR3A = 0;
      TCCR3B = _BV(CS10) |
               _BV(WGM33)|
               _BV(WGM32);

      // Buffer incoming frames every 1ms
      ICR3 = 16000;
      TIMSK3 = _BV(ICIE3);

  #elif MCU_VARIANT == MCU_ESP32
      // No interrupt-based polling on ESP32
  #endif

}

#if MCU_VARIANT == MCU_1284P || MCU_VARIANT == MCU_2560
  ISR(TIMER3_CAPT_vect) { buffer_serial(); }
#endif
