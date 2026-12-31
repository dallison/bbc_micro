//
//  BBC Micro emulator window for DaveOS davewm.
//  The machine core stays in this tree. The window is an XRGB8888
//  shared buffer, and keys arrive as USB HID press and release.
//

#include "bbc_hardware.h"
#include "bbc_session.h"

#include "proto/davewm_phaser_c/proto/davewm.phaser.c.h"
#include "subspace.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static const int kFrameCycles = 40000;
static const int kBusSlots = 64;
static const int kBusSlotSize = 4096;
static const uint32_t kProtoVersion = 1;

typedef struct {
  bool used;
  unsigned code;
  int column;
  int row;
  int shift_force;
  int frames;
  bool released;
} HeldKey;

typedef struct {
  SubspaceClient client;
  SubspacePublisher requests;
  SubspaceSubscriber events;
  uint32_t client_id;
  uint32_t window_id;
} Wm;

static bool g_host_shift = false;
static bool g_shift_l = false;
static bool g_shift_r = false;
static bool g_ctrl_l = false;
static bool g_ctrl_r = false;
static bool g_alt_l = false;
static bool g_alt_r = false;
static bool g_gui_l = false;
static bool g_gui_r = false;
static HeldKey g_held[16];
static int g_caps_pulse = 0;
static Wm g_wm;
static int g_shm_fd = -1;
static uint8_t* g_pixels = NULL;
static char g_shm_name[64];
static int g_win_w = 640;
static int g_win_h = 512;
static int g_saved_w = 640;
static int g_saved_h = 512;
static int g_screen_w = 0;
static int g_screen_h = 0;
static int g_view_x = 0;
static int g_view_y = 0;
static int g_view_w = 640;
static int g_view_h = 512;
static uint32_t g_stride = 640 * 4;
static size_t g_map_bytes = 0;
static uint8_t g_prev_fb[BBC_FB_WIDTH * BBC_FB_HEIGHT * 3];
static int g_prev_src_w = 0;
static int g_prev_src_h = 0;
static int g_prev_win_w = 0;
static int g_prev_win_h = 0;
static bool g_force_full_blit = true;
static bool g_running = true;
static int g_fire0 = 0;
static int g_fire1 = 0;
static int g_ptr_x = 0;
static int g_ptr_y = 0;
static bool g_ptr_valid = false;
static bool g_focused = true;
static int g_pcm_fd = -1;
static pthread_mutex_t g_audio_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_audio_ready = PTHREAD_COND_INITIALIZER;
static bool g_audio_run = false;
static pthread_t g_audio_thread;
static int g_audio_started = 0;

static uint64_t MonoNs(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static bool PublishRequest(phaser_davewm_ClientMessage* msg) {
  PhaserBytes native = phaser_davewm_ClientMessage_native_payload(msg);
  SubspacePublisherSlot slot;
  bool ok = false;
  if (native.data == NULL || native.size == 0) {
    phaser_free(native.data);
    return false;
  }
  if (!subspace_get_message_buffer(&g_wm.requests, native.size, &slot) ||
      slot.buffer == NULL || slot.capacity < native.size) {
    subspace_cancel_publish(&g_wm.requests);
    phaser_free(native.data);
    return false;
  }
  memcpy(slot.buffer, native.data, native.size);
  ok = subspace_publish_message(&g_wm.requests, native.size) != 0;
  phaser_free(native.data);
  return ok;
}

static void DrainPollFd(int fd) {
  struct pollfd pfd;
  uint64_t junk = 0;
  if (fd < 0) {
    return;
  }
  pfd.fd = fd;
  pfd.events = POLLIN;
  pfd.revents = 0;
  if (poll(&pfd, 1, 0) > 0) {
    (void)read(fd, &junk, sizeof(junk));
  }
}

static bool ReadEvent(phaser_davewm_ServerMessage** out, bool wait) {
  SubspaceMessage incoming;
  phaser_davewm_ServerMessage* msg;
  /* Clear the trigger before reading so a later poll can block. */
  DrainPollFd(g_wm.events.poll_fd);
  if (!subspace_read_message(&g_wm.events, &incoming, wait) ||
      incoming.buffer == NULL || incoming.length == 0) {
    return false;
  }
  msg = phaser_davewm_ServerMessage_new(incoming.length + 64);
  if (msg == NULL ||
      !phaser_davewm_ServerMessage_parse_native_payload(
          msg, (const uint8_t*)incoming.buffer, incoming.length)) {
    phaser_davewm_ServerMessage_free(msg);
    (void)subspace_release_message(&g_wm.events, &incoming);
    return false;
  }
  (void)subspace_release_message(&g_wm.events, &incoming);
  *out = msg;
  return true;
}

static void SyncShift(void) {
  int forced = -1;
  int i;
  if (!g_ready || g_cpu.bbc == NULL) {
    return;
  }
  for (i = 0; i < 16; i++) {
    if (g_held[i].used && g_held[i].shift_force >= 0) {
      forced = g_held[i].shift_force;
    }
  }
  BbcMachineSetKey(g_cpu.bbc, 0, 0, forced >= 0 ? forced != 0 : g_host_shift);
}

static void ReleaseHostKeyNow(unsigned code) {
  int i;
  for (i = 0; i < 16; i++) {
    if (!g_held[i].used || g_held[i].code != code) {
      continue;
    }
    BbcMachineSetKey(g_cpu.bbc, g_held[i].column, g_held[i].row, false);
    g_held[i].used = false;
    g_held[i].frames = 0;
    g_held[i].released = false;
  }
  SyncShift();
}

static void ReleaseHostKey(unsigned code) {
  int i;
  for (i = 0; i < 16; i++) {
    if (!g_held[i].used || g_held[i].code != code) {
      continue;
    }
    if (g_held[i].frames > 0) {
      g_held[i].released = true;
      if (g_held[i].shift_force < 0) {
        g_held[i].shift_force = g_host_shift ? 1 : 0;
      }
      continue;
    }
    BbcMachineSetKey(g_cpu.bbc, g_held[i].column, g_held[i].row, false);
    g_held[i].used = false;
  }
  SyncShift();
}

static void ReleaseAllKeys(void) {
  int i;
  for (i = 0; i < 16; i++) {
    if (!g_held[i].used) {
      continue;
    }
    BbcMachineSetKey(g_cpu.bbc, g_held[i].column, g_held[i].row, false);
    g_held[i].used = false;
    g_held[i].frames = 0;
    g_held[i].released = false;
  }
  g_host_shift = false;
  g_shift_l = false;
  g_shift_r = false;
  g_ctrl_l = false;
  g_ctrl_r = false;
  g_alt_l = false;
  g_alt_r = false;
  g_gui_l = false;
  g_gui_r = false;
  g_fire0 = 0;
  g_fire1 = 0;
  g_caps_pulse = 0;
  if (g_ready && g_cpu.bbc != NULL) {
    BbcMachineSetKey(g_cpu.bbc, 0, 0, false);
    BbcMachineSetKey(g_cpu.bbc, 1, 0, false);
    BbcMachineSetKey(g_cpu.bbc, 0, 4, false);
    BbcMachineSetFire(g_cpu.bbc, 0, false);
    BbcMachineSetFire(g_cpu.bbc, 1, false);
  }
}

static bool GlyphToBbc(unsigned ch, int* column, int* row, bool* need_shift) {
  static const int kDigit[10][2] = {
      {7, 2}, {0, 3}, {1, 3}, {1, 1}, {2, 1},
      {3, 1}, {4, 3}, {4, 2}, {5, 1}, {6, 2},
  };
  struct {
    unsigned ch;
    int column;
    int row;
    bool shift;
  } keys[] = {
      {'!', 0, 3, true},  {'"', 1, 3, true},  {'#', 1, 1, true},
      {'$', 2, 1, true},  {'%', 3, 1, true},  {'&', 4, 3, true},
      {'\'', 4, 2, true}, {'(', 5, 1, true},  {')', 6, 2, true},
      {'=', 7, 1, true},  {'~', 8, 1, true},  {'|', 8, 7, true},
      {'{', 8, 3, true},  {'+', 7, 5, true},  {'*', 8, 4, true},
      {'}', 8, 5, true},  {'<', 6, 6, true},  {'>', 7, 6, true},
      {'?', 8, 6, true},  {'`', 8, 2, true},  {'-', 7, 1, false},
      {'^', 8, 1, false}, {'\\', 8, 7, false}, {'@', 7, 4, false},
      {'[', 8, 3, false}, {'_', 8, 2, false}, {';', 7, 5, false},
      {':', 8, 4, false}, {']', 8, 5, false}, {',', 6, 6, false},
      {'.', 7, 6, false}, {'/', 8, 6, false}, {' ', 2, 6, false},
  };
  size_t i;
  if (ch >= '0' && ch <= '9') {
    *column = kDigit[ch - '0'][0];
    *row = kDigit[ch - '0'][1];
    *need_shift = false;
    return true;
  }
  for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
    if (keys[i].ch == ch) {
      *column = keys[i].column;
      *row = keys[i].row;
      *need_shift = keys[i].shift;
      return true;
    }
  }
  return false;
}

static bool LetterToBbc(unsigned ch, int* column, int* row) {
  static const int cells[26][2] = {
      {1, 4}, {4, 6}, {2, 5}, {2, 3}, {2, 2}, {3, 4}, {3, 5}, {4, 5}, {5, 2},
      {5, 4}, {6, 4}, {6, 5}, {5, 6}, {5, 5}, {6, 3}, {7, 3}, {0, 1}, {3, 3},
      {1, 5}, {3, 2}, {5, 3}, {3, 6}, {1, 2}, {2, 4}, {4, 4}, {1, 6},
  };
  if (ch >= 'A' && ch <= 'Z') {
    ch = ch - 'A' + 'a';
  }
  if (ch < 'a' || ch > 'z') {
    return false;
  }
  *column = cells[ch - 'a'][0];
  *row = cells[ch - 'a'][1];
  return true;
}

static unsigned HidChar(uint32_t usage, bool shift) {
  if (usage >= 0x04 && usage <= 0x1d) {
    unsigned ch = (unsigned)('a' + (usage - 0x04));
    return shift ? ch - 32 : ch;
  }
  if (usage >= 0x1e && usage <= 0x27) {
    static const char kPlain[] = "1234567890";
    static const char kShift[] = "!@#$%^&*()";
    int i = (int)(usage - 0x1e);
    return (unsigned char)(shift ? kShift[i] : kPlain[i]);
  }
  switch (usage) {
    case 0x2c: return ' ';
    case 0x2d: return shift ? '_' : '-';
    case 0x2e: return shift ? '+' : '=';
    case 0x2f: return shift ? '{' : '[';
    case 0x30: return shift ? '}' : ']';
    case 0x31: return shift ? '|' : '\\';
    case 0x33: return shift ? ':' : ';';
    case 0x34: return shift ? '"' : '\'';
    case 0x35: return shift ? '~' : '`';
    case 0x36: return shift ? '<' : ',';
    case 0x37: return shift ? '>' : '.';
    case 0x38: return shift ? '?' : '/';
    default: return 0;
  }
}

static bool MapHid(uint32_t usage, int* column, int* row, int* shift_force) {
  static const int kFn[10][2] = {
      {1, 7}, {2, 7}, {3, 7}, {4, 1}, {4, 7},
      {5, 7}, {6, 1}, {6, 7}, {7, 7}, {0, 2},
  };
  unsigned ch;
  bool need_shift = false;
  *shift_force = -1;
  if (usage >= 0x3a && usage <= 0x43) {
    *column = kFn[usage - 0x3a][0];
    *row = kFn[usage - 0x3a][1];
    return true;
  }
  if (usage == 0x29) {
    *column = 0;
    *row = 7;
    return true;
  }
  if (usage == 0x2b) {
    *column = 0;
    *row = 6;
    return true;
  }
  if (usage == 0x28 || usage == 0x58) {
    *column = 9;
    *row = 4;
    return true;
  }
  if (usage == 0x2a || usage == 0x4c) {
    *column = 9;
    *row = 5;
    return true;
  }
  if (usage == 0x4d) {
    *column = 9;
    *row = 6;
    return true;
  }
  if (usage == 0x50) {
    *column = 9;
    *row = 1;
    return true;
  }
  if (usage == 0x4f) {
    *column = 9;
    *row = 7;
    return true;
  }
  if (usage == 0x51) {
    *column = 9;
    *row = 2;
    return true;
  }
  if (usage == 0x52) {
    *column = 9;
    *row = 3;
    return true;
  }
  if (g_cpu.bbc != NULL && BbcMachineIsMaster(g_cpu.bbc)) {
    static const int kPad[][3] = {
        {0x62, 10, 6}, {0x59, 11, 6}, {0x5a, 12, 7}, {0x5b, 12, 6},
        {0x5c, 10, 7}, {0x5d, 11, 7}, {0x5e, 10, 1}, {0x5f, 11, 1},
        {0x60, 10, 2}, {0x61, 11, 2}, {0x57, 10, 3}, {0x56, 11, 3},
        {0x54, 10, 4}, {0x63, 12, 4}, {0x55, 11, 5}, {0x67, 10, 5},
    };
    size_t i;
    for (i = 0; i < sizeof(kPad) / sizeof(kPad[0]); i++) {
      if (kPad[i][0] == (int)usage) {
        *column = kPad[i][1];
        *row = kPad[i][2];
        return true;
      }
    }
  }
  ch = HidChar(usage, g_host_shift);
  if (ch >= 'A' && ch <= 'Z') {
    ch = ch - 'A' + 'a';
  }
  if (LetterToBbc(ch, column, row)) {
    return true;
  }
  if (ch != 0 && GlyphToBbc(ch, column, row, &need_shift)) {
    if (ch != ' ') {
      *shift_force = need_shift ? 1 : 0;
    }
    return true;
  }
  return false;
}

static bool HostQuitChord(void) {
  return g_alt_l || g_alt_r || g_gui_l || g_gui_r;
}

static void ToggleFullscreen(void);

static void PressHid(uint32_t usage) {
  int column = 0;
  int row = 0;
  int shift_force = -1;
  int slot;
  int i;
  // F11, Alt+Q, Alt+F4, and GUI+Q (Cmd-Q on a Mac keyboard) quit.
  if (usage == 0x44 || (HostQuitChord() && (usage == 0x14 || usage == 0x3d))) {
    g_running = false;
    return;
  }
  // Alt+Return / Alt+F (Cmd+Return / Cmd+F on a Mac keyboard) toggles
  // fullscreen.
  if (HostQuitChord() && (usage == 0x28 || usage == 0x58 || usage == 0x09)) {
    ToggleFullscreen();
    return;
  }
  if (usage == 0x45) {
    W65C02InterpreterResetCpu(&g_cpu);
    return;
  }
  if (usage == 0xe2 || usage == 0xe6) {
    if (usage == 0xe2) {
      g_alt_l = true;
    } else {
      g_alt_r = true;
    }
    return;
  }
  if (usage == 0xe3 || usage == 0xe7) {
    if (usage == 0xe3) {
      g_gui_l = true;
    } else {
      g_gui_r = true;
    }
    return;
  }
  if (usage == 0xe1 || usage == 0xe5) {
    if (usage == 0xe1) {
      g_shift_l = true;
    } else {
      g_shift_r = true;
    }
    g_host_shift = g_shift_l || g_shift_r;
    SyncShift();
    return;
  }
  if (usage == 0xe0 || usage == 0xe4) {
    if (usage == 0xe0) {
      g_ctrl_l = true;
    } else {
      g_ctrl_r = true;
    }
    if (g_cpu.bbc != NULL) {
      BbcMachineSetKey(g_cpu.bbc, 1, 0, g_ctrl_l || g_ctrl_r);
    }
    return;
  }
  if (usage == 0x39) {
    if (g_cpu.bbc == NULL) {
      return;
    }
    BbcMachineSetKey(g_cpu.bbc, 0, 4, true);
    if (!BbcSessionGameCaps()) {
      g_caps_pulse = 2;
    }
    return;
  }
  for (i = 0; i < 16; i++) {
    if (g_held[i].used && !g_held[i].released && g_held[i].code == usage) {
      return;
    }
  }
  ReleaseHostKeyNow(usage);
  if (!MapHid(usage, &column, &row, &shift_force)) {
    return;
  }
  for (slot = 0; slot < 16; slot++) {
    if (!g_held[slot].used) {
      break;
    }
  }
  if (slot == 16) {
    return;
  }
  g_held[slot].used = true;
  g_held[slot].code = usage;
  g_held[slot].column = column;
  g_held[slot].row = row;
  g_held[slot].shift_force = shift_force;
  g_held[slot].frames = 2;
  g_held[slot].released = false;
  SyncShift();
  BbcMachineSetKey(g_cpu.bbc, column, row, true);
}

static void ReleaseHid(uint32_t usage) {
  if (usage == 0xe1 || usage == 0xe5) {
    if (usage == 0xe1) {
      g_shift_l = false;
    } else {
      g_shift_r = false;
    }
    g_host_shift = g_shift_l || g_shift_r;
    SyncShift();
    return;
  }
  if (usage == 0xe0 || usage == 0xe4) {
    if (usage == 0xe0) {
      g_ctrl_l = false;
    } else {
      g_ctrl_r = false;
    }
    if (g_cpu.bbc != NULL) {
      BbcMachineSetKey(g_cpu.bbc, 1, 0, g_ctrl_l || g_ctrl_r);
    }
    return;
  }
  if (usage == 0xe2 || usage == 0xe6) {
    if (usage == 0xe2) {
      g_alt_l = false;
    } else {
      g_alt_r = false;
    }
    return;
  }
  if (usage == 0xe3 || usage == 0xe7) {
    if (usage == 0xe3) {
      g_gui_l = false;
    } else {
      g_gui_r = false;
    }
    return;
  }
  if (usage == 0x39) {
    if (BbcSessionGameCaps() && g_cpu.bbc != NULL) {
      BbcMachineSetKey(g_cpu.bbc, 0, 4, false);
    }
    return;
  }
  ReleaseHostKey(usage);
}

static bool MakeShm(const char* name, size_t bytes) {
  void* p;
  if (g_pixels != NULL) {
    munmap(g_pixels, g_map_bytes);
    g_pixels = NULL;
    g_map_bytes = 0;
  }
  if (g_shm_fd >= 0) {
    close(g_shm_fd);
    g_shm_fd = -1;
  }
  (void)shm_unlink(name);
  g_shm_fd = shm_open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
  if (g_shm_fd < 0) {
    return false;
  }
  if (ftruncate(g_shm_fd, (off_t)bytes) != 0) {
    close(g_shm_fd);
    shm_unlink(name);
    g_shm_fd = -1;
    return false;
  }
  p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, g_shm_fd, 0);
  if (p == MAP_FAILED) {
    close(g_shm_fd);
    shm_unlink(name);
    g_shm_fd = -1;
    return false;
  }
  memset(p, 0, bytes);
  g_pixels = (uint8_t*)p;
  g_map_bytes = bytes;
  return true;
}

// Original 16×16 owl for the davewm dock. Front-facing, cream on the
// compositor plate.
static bool SetOwlIcon(void) {
  static const char* const rows[16] = {
      "................", "..Y..........Y..", ".YYY........YYY.",
      ".YYYYYYYYYYYYYY.", "YYYY.WWYYWW.YYYY", "YYYY.WKYYKW.YYYY",
      ".YYYYYYOOYYYYYY.", ".YYYYYYYYYYYYYY.", "..YYYYYYYYYYYY..",
      ".YY.YYYYYYYY.YY.", ".YYYYYYYYYYYYYY.", "..YYYYYYYYYYYY..",
      "...YYYYYYYYYY...", "....YY....YY....", "...YYY....YYY...",
      "................",
  };
  uint32_t pixels[16 * 16];
  int y;
  int x;
  for (y = 0; y < 16; y++) {
    for (x = 0; x < 16; x++) {
      uint32_t c = 0x00182030u;
      switch (rows[y][x]) {
        case 'Y':
          c = 0x00f0e0b0u;
          break;
        case 'W':
          c = 0x00f0f4f8u;
          break;
        case 'K':
          c = 0x00101820u;
          break;
        case 'O':
          c = 0x00e09030u;
          break;
        default:
          break;
      }
      pixels[y * 16 + x] = c;
    }
  }
  {
    phaser_davewm_ClientMessage* msg = phaser_davewm_ClientMessage_new(2048);
    phaser_davewm_SetIcon* si =
        phaser_davewm_ClientMessage_mutable_set_icon(msg);
    bool ok;
    phaser_davewm_SetIcon_set_id(si, g_wm.window_id);
    phaser_davewm_SetIcon_set_width(si, 16);
    phaser_davewm_SetIcon_set_height(si, 16);
    phaser_davewm_SetIcon_set_pixels(si, (const uint8_t*)pixels,
                                     sizeof(pixels));
    phaser_davewm_SetIcon_free(si);
    ok = PublishRequest(msg);
    phaser_davewm_ClientMessage_free(msg);
    return ok;
  }
}

static bool AttachBuffer(void) {
  phaser_davewm_ClientMessage* msg = phaser_davewm_ClientMessage_new(1024);
  phaser_davewm_SetBuffer* sb =
      phaser_davewm_ClientMessage_mutable_set_buffer(msg);
  bool ok;
  phaser_davewm_SetBuffer_set_id(sb, g_wm.window_id);
  phaser_davewm_SetBuffer_set_shm_path(sb, (const uint8_t*)g_shm_name,
                                       strlen(g_shm_name));
  phaser_davewm_SetBuffer_set_width(sb, (uint32_t)g_win_w);
  phaser_davewm_SetBuffer_set_height(sb, (uint32_t)g_win_h);
  phaser_davewm_SetBuffer_set_stride(sb, g_stride);
  phaser_davewm_SetBuffer_set_format(sb, 1);
  phaser_davewm_SetBuffer_free(sb);
  ok = PublishRequest(msg);
  phaser_davewm_ClientMessage_free(msg);
  return ok;
}

static bool DestroyWindow(void) {
  phaser_davewm_ClientMessage* msg = phaser_davewm_ClientMessage_new(1024);
  phaser_davewm_DestroyWindow* dw =
      phaser_davewm_ClientMessage_mutable_destroy_window(msg);
  bool ok;
  phaser_davewm_DestroyWindow_set_id(dw, g_wm.window_id);
  phaser_davewm_DestroyWindow_free(dw);
  ok = PublishRequest(msg);
  phaser_davewm_ClientMessage_free(msg);
  return ok;
}

static bool DamageAll(void) {
  phaser_davewm_ClientMessage* msg = phaser_davewm_ClientMessage_new(1024);
  phaser_davewm_Damage* d = phaser_davewm_ClientMessage_mutable_damage(msg);
  bool ok;
  phaser_davewm_Damage_set_id(d, g_wm.window_id);
  phaser_davewm_Damage_set_x(d, 0);
  phaser_davewm_Damage_set_y(d, 0);
  phaser_davewm_Damage_set_width(d, g_win_w);
  phaser_davewm_Damage_set_height(d, g_win_h);
  phaser_davewm_Damage_free(d);
  ok = PublishRequest(msg);
  phaser_davewm_ClientMessage_free(msg);
  return ok;
}

static void ComputeViewport(void) {
  if (!BbcSessionFullscreen()) {
    g_view_x = 0;
    g_view_y = 0;
    g_view_w = g_win_w < 1 ? 1 : g_win_w;
    g_view_h = g_win_h < 1 ? 1 : g_win_h;
    return;
  }
  // Fit a 4:3 CRT picture in the middle of the screen.
  if (g_win_w * 3 >= g_win_h * 4) {
    g_view_h = g_win_h;
    g_view_w = (g_win_h * 4 + 1) / 3;
  } else {
    g_view_w = g_win_w;
    g_view_h = (g_win_w * 3 + 2) / 4;
  }
  if (g_view_w < 1) {
    g_view_w = 1;
  }
  if (g_view_h < 1) {
    g_view_h = 1;
  }
  g_view_x = (g_win_w - g_view_w) / 2;
  g_view_y = (g_win_h - g_view_h) / 2;
}

static bool ResizeWindow(int w, int h) {
  if (w < 1) {
    w = 1;
  }
  if (h < 1) {
    h = 1;
  }
  g_win_w = w;
  g_win_h = h;
  g_stride = (uint32_t)w * 4u;
  ComputeViewport();
  if (!MakeShm(g_shm_name, (size_t)g_stride * (size_t)g_win_h)) {
    return false;
  }
  g_force_full_blit = true;
  return AttachBuffer();
}

static bool SendConfigure(bool fullscreen) {
  phaser_davewm_ClientMessage* msg = phaser_davewm_ClientMessage_new(1024);
  phaser_davewm_Configure* cfg =
      phaser_davewm_ClientMessage_mutable_configure(msg);
  bool ok;
  phaser_davewm_Configure_set_id(cfg, g_wm.window_id);
  phaser_davewm_Configure_set_x(cfg, -1);
  phaser_davewm_Configure_set_y(cfg, -1);
  phaser_davewm_Configure_set_width(cfg, 0);
  phaser_davewm_Configure_set_height(cfg, 0);
  phaser_davewm_Configure_set_fullscreen(cfg, fullscreen);
  phaser_davewm_Configure_free(cfg);
  ok = PublishRequest(msg);
  phaser_davewm_ClientMessage_free(msg);
  return ok;
}

static void ToggleFullscreen(void) {
  bool full;
  if (g_wm.window_id == 0 || g_screen_w <= 0 || g_screen_h <= 0) {
    return;
  }
  ReleaseAllKeys();
  full = !BbcSessionFullscreen();
  BbcSessionSetFullscreen(full);
  if (full) {
    g_saved_w = g_win_w;
    g_saved_h = g_win_h;
  }
  if (!SendConfigure(full)) {
    BbcSessionSetFullscreen(!full);
    return;
  }
  if (full) {
    (void)ResizeWindow(g_screen_w, g_screen_h);
  } else {
    (void)ResizeWindow(g_saved_w, g_saved_h);
  }
}

static void BlitFrame(void) {
  const uint8_t* src;
  int width;
  int height;
  int y;
  int dirty0 = -1;
  int dirty1 = -1;
  bool full;
  if (g_cpu.bbc == NULL || g_pixels == NULL || g_win_w <= 0 || g_win_h <= 0) {
    return;
  }
  BbcMachinePresentFrame(g_cpu.bbc, g_cpu.turbo);
  width = BbcFrameWidth(g_cpu.bbc);
  height = BbcFrameHeight(g_cpu.bbc);
  if (width <= 0 || height <= 0) {
    return;
  }
  if (width > BBC_FB_WIDTH) {
    width = BBC_FB_WIDTH;
  }
  if (height > BBC_FB_HEIGHT) {
    height = BBC_FB_HEIGHT;
  }
  src = BbcFramebuffer(g_cpu.bbc);
  ComputeViewport();
  full = g_force_full_blit || width != g_prev_src_w || height != g_prev_src_h ||
         g_win_w != g_prev_win_w || g_win_h != g_prev_win_h ||
         BbcSessionFullscreen();
  for (y = 0; y < height; y++) {
    const uint8_t* srow = src + (size_t)y * BBC_FB_WIDTH * 3;
    uint8_t* prow = g_prev_fb + (size_t)y * BBC_FB_WIDTH * 3;
    if (full || memcmp(srow, prow, (size_t)width * 3) != 0) {
      memcpy(prow, srow, (size_t)width * 3);
      if (dirty0 < 0) {
        dirty0 = y;
      }
      dirty1 = y;
    }
  }
  g_prev_src_w = width;
  g_prev_src_h = height;
  g_prev_win_w = g_win_w;
  g_prev_win_h = g_win_h;
  g_force_full_blit = false;
  if (dirty0 < 0) {
    return;
  }
  if (full && (g_view_x > 0 || g_view_y > 0 || g_view_w != g_win_w ||
               g_view_h != g_win_h)) {
    memset(g_pixels, 0, g_map_bytes);
  }
  for (y = 0; y < g_view_h; y++) {
    int sy = y * height / g_view_h;
    int x;
    uint8_t* row;
    if (sy >= height) {
      sy = height - 1;
    }
    if (!full && (sy < dirty0 || sy > dirty1)) {
      continue;
    }
    row = g_pixels + (size_t)(g_view_y + y) * g_stride + (size_t)g_view_x * 4;
    for (x = 0; x < g_view_w; x++) {
      int sx = x * width / g_view_w;
      const uint8_t* p;
      uint32_t color;
      if (sx >= width) {
        sx = width - 1;
      }
      p = src + ((size_t)sy * BBC_FB_WIDTH + (size_t)sx) * 3;
      color = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | (uint32_t)p[2];
      memcpy(row + (size_t)x * 4, &color, 4);
    }
  }
  (void)DamageAll();
}

static void UpdatePointer(void) {
  if (g_cpu.bbc == NULL || BbcMachineJoystickRemoteActive(g_cpu.bbc)) {
    return;
  }
  ComputeViewport();
  if (g_ptr_valid && g_ptr_x >= g_view_x && g_ptr_y >= g_view_y &&
      g_ptr_x < g_view_x + g_view_w && g_ptr_y < g_view_y + g_view_h &&
      g_view_w > 1 && g_view_h > 1) {
    int px = g_ptr_x - g_view_x;
    int py = g_ptr_y - g_view_y;
    BbcMachineSetAnalogue(g_cpu.bbc, 0, px * 65535 / (g_view_w - 1));
    BbcMachineSetAnalogue(g_cpu.bbc, 1, py * 65535 / (g_view_h - 1));
  } else {
    BbcMachineSetAnalogue(g_cpu.bbc, 0, 0x8000);
    BbcMachineSetAnalogue(g_cpu.bbc, 1, 0x8000);
  }
  BbcMachineSetFire(g_cpu.bbc, 0, g_fire0 != 0);
  BbcMachineSetFire(g_cpu.bbc, 1, g_fire1 != 0);
}

static void Tick(bool draw) {
  int cycles = 0;
  int budget = kFrameCycles;
  int limit;
  int i;
  bool released_any = false;
  uint64_t started;
  if (!g_ready || !g_cpu.running) {
    g_running = false;
    return;
  }
  UpdatePointer();
  if (g_cpu.clock_mhz > 0) {
    budget = kFrameCycles * g_cpu.clock_mhz / 2;
    if (budget < 1) {
      budget = 1;
    }
  }
  limit = g_cpu.turbo ? 2000000 : budget;
  started = MonoNs();
  while (cycles < limit && g_cpu.running) {
    int step = W65C02InterpreterStep(&g_cpu);
    if (step <= 0) {
      break;
    }
    cycles += step;
    if (!g_cpu.turbo && cycles >= budget) {
      break;
    }
    if (g_cpu.turbo && cycles > kFrameCycles && MonoNs() - started > 8000000ull) {
      break;
    }
  }
  if (g_audio_started) {
    pthread_mutex_lock(&g_audio_lock);
    pthread_cond_signal(&g_audio_ready);
    pthread_mutex_unlock(&g_audio_lock);
  }
  if (g_cpu.bbc != NULL) {
    for (i = 0; i < 16; i++) {
      if (!g_held[i].used || g_held[i].frames <= 0) {
        continue;
      }
      g_held[i].frames--;
      if (g_held[i].frames == 0 && g_held[i].released) {
        BbcMachineSetKey(g_cpu.bbc, g_held[i].column, g_held[i].row, false);
        g_held[i].used = false;
        released_any = true;
      }
    }
    if (released_any) {
      SyncShift();
    }
  }
  if (g_caps_pulse > 0 && g_cpu.bbc != NULL && !BbcSessionGameCaps()) {
    g_caps_pulse--;
    if (g_caps_pulse == 0) {
      BbcMachineSetKey(g_cpu.bbc, 0, 4, false);
    }
  }
  if (draw) {
    BlitFrame();
  }
}

static void HandleServer(phaser_davewm_ServerMessage* msg) {
  if (phaser_davewm_ServerMessage_has_key(msg)) {
    phaser_davewm_Key* key = phaser_davewm_ServerMessage_key(msg);
    if (phaser_davewm_Key_window_id(key) == g_wm.window_id &&
        phaser_davewm_Key_hid(key) != 0) {
      if (phaser_davewm_Key_pressed(key)) {
        PressHid(phaser_davewm_Key_hid(key));
      } else {
        ReleaseHid(phaser_davewm_Key_hid(key));
      }
    }
    phaser_davewm_Key_free(key);
    return;
  }
  if (phaser_davewm_ServerMessage_has_button(msg)) {
    phaser_davewm_Button* button = phaser_davewm_ServerMessage_button(msg);
    if (phaser_davewm_Button_window_id(button) == g_wm.window_id) {
      uint32_t which = phaser_davewm_Button_button(button);
      bool down = phaser_davewm_Button_pressed(button) != 0;
      g_ptr_x = phaser_davewm_Button_x(button);
      g_ptr_y = phaser_davewm_Button_y(button);
      g_ptr_valid = true;
      if (which == 1) {
        g_fire0 = down ? 1 : 0;
      } else if (which == 2 || which == 3) {
        g_fire1 = down ? 1 : 0;
      }
    }
    phaser_davewm_Button_free(button);
    return;
  }
  if (phaser_davewm_ServerMessage_has_motion(msg)) {
    phaser_davewm_Motion* motion = phaser_davewm_ServerMessage_motion(msg);
    if (phaser_davewm_Motion_window_id(motion) == g_wm.window_id) {
      g_ptr_x = phaser_davewm_Motion_x(motion);
      g_ptr_y = phaser_davewm_Motion_y(motion);
      g_ptr_valid = true;
    }
    phaser_davewm_Motion_free(motion);
    return;
  }
  if (phaser_davewm_ServerMessage_has_focus(msg)) {
    phaser_davewm_Focus* focus = phaser_davewm_ServerMessage_focus(msg);
    if (phaser_davewm_Focus_window_id(focus) == g_wm.window_id) {
      g_focused = phaser_davewm_Focus_focused(focus) != 0;
      if (!g_focused) {
        ReleaseAllKeys();
      }
    }
    phaser_davewm_Focus_free(focus);
    return;
  }
  if (phaser_davewm_ServerMessage_has_close(msg)) {
    phaser_davewm_Close* close_msg = phaser_davewm_ServerMessage_close(msg);
    if (phaser_davewm_Close_window_id(close_msg) == g_wm.window_id) {
      g_running = false;
    }
    phaser_davewm_Close_free(close_msg);
    return;
  }
  if (phaser_davewm_ServerMessage_has_resized(msg)) {
    phaser_davewm_Resized* resized = phaser_davewm_ServerMessage_resized(msg);
    if (phaser_davewm_Resized_window_id(resized) == g_wm.window_id) {
      int w = (int)phaser_davewm_Resized_width(resized);
      int h = (int)phaser_davewm_Resized_height(resized);
      if (w != g_win_w || h != g_win_h) {
        (void)ResizeWindow(w, h);
      } else {
        g_force_full_blit = true;
      }
    }
    phaser_davewm_Resized_free(resized);
  }
}

static bool WaitHello(void) {
  int i;
  for (i = 0; i < 40; i++) {
    phaser_davewm_ServerMessage* msg = NULL;
    while (ReadEvent(&msg, false)) {
      bool ok = false;
      if (phaser_davewm_ServerMessage_has_hello_reply(msg)) {
        phaser_davewm_HelloReply* reply =
            phaser_davewm_ServerMessage_hello_reply(msg);
        PhaserBytes err = phaser_davewm_HelloReply_error(reply);
        ok = phaser_davewm_HelloReply_client_id(reply) == g_wm.client_id &&
             (err.data == NULL || err.size == 0);
        if (ok) {
          g_screen_w = (int)phaser_davewm_HelloReply_screen_width(reply);
          g_screen_h = (int)phaser_davewm_HelloReply_screen_height(reply);
        }
        phaser_free(err.data);
        phaser_davewm_HelloReply_free(reply);
      }
      phaser_davewm_ServerMessage_free(msg);
      if (ok) {
        return true;
      }
    }
    {
      struct pollfd pfd;
      pfd.fd = g_wm.events.poll_fd;
      pfd.events = POLLIN;
      pfd.revents = 0;
      if (poll(&pfd, 1, 50) < 0 && errno != EINTR) {
        return false;
      }
    }
  }
  return false;
}

static uint32_t WaitWindow(void) {
  int i;
  for (i = 0; i < 40; i++) {
    phaser_davewm_ServerMessage* msg = NULL;
    while (ReadEvent(&msg, false)) {
      uint32_t id = 0;
      if (phaser_davewm_ServerMessage_has_window_id(msg)) {
        phaser_davewm_WindowId* wid = phaser_davewm_ServerMessage_window_id(msg);
        if (phaser_davewm_WindowId_client_id(wid) == g_wm.client_id) {
          PhaserBytes err = phaser_davewm_WindowId_error(wid);
          if (err.data == NULL || err.size == 0) {
            id = phaser_davewm_WindowId_id(wid);
          }
          phaser_free(err.data);
        }
        phaser_davewm_WindowId_free(wid);
      }
      phaser_davewm_ServerMessage_free(msg);
      if (id != 0) {
        return id;
      }
    }
    {
      struct pollfd pfd;
      pfd.fd = g_wm.events.poll_fd;
      pfd.events = POLLIN;
      pfd.revents = 0;
      if (poll(&pfd, 1, 50) < 0 && errno != EINTR) {
        return 0;
      }
    }
  }
  return 0;
}

static bool OpenWindow(void) {
  SubspacePublisherOptions opts;
  memset(&g_wm, 0, sizeof(g_wm));
  if (!subspace_client_init(&g_wm.client, "bbc")) {
    fprintf(stderr, "bbc: subspace init failed: %s\n", g_wm.client.error);
    return false;
  }
  g_wm.client_id = (uint32_t)getpid();
  if (!subspace_create_subscriber(&g_wm.client, "/davewm/events", true,
                                  &g_wm.events)) {
    fprintf(stderr, "bbc: events: %s\n", g_wm.events.error);
    return false;
  }
  memset(&opts, 0, sizeof(opts));
  opts.num_slots = kBusSlots;
  opts.slot_size = kBusSlotSize;
  opts.reliable = true;
  opts.max_slot_size = 256 * 1024;
  if (!subspace_create_publisher_opts(&g_wm.client, "/davewm/requests", &opts,
                                      &g_wm.requests)) {
    fprintf(stderr, "bbc: requests: %s\n", g_wm.requests.error);
    return false;
  }
  {
    phaser_davewm_ClientMessage* msg = phaser_davewm_ClientMessage_new(1024);
    phaser_davewm_Hello* hello = phaser_davewm_ClientMessage_mutable_hello(msg);
    const char* name = "bbc";
    phaser_davewm_Hello_set_version(hello, kProtoVersion);
    phaser_davewm_Hello_set_client_id(hello, g_wm.client_id);
    phaser_davewm_Hello_set_client_name(hello, (const uint8_t*)name,
                                        strlen(name));
    phaser_davewm_Hello_free(hello);
    if (!PublishRequest(msg) || !WaitHello()) {
      fprintf(stderr, "bbc: no davewm display. Start this from the desktop.\n");
      phaser_davewm_ClientMessage_free(msg);
      return false;
    }
    phaser_davewm_ClientMessage_free(msg);
  }
  {
    phaser_davewm_ClientMessage* msg = phaser_davewm_ClientMessage_new(1024);
    phaser_davewm_CreateWindow* cw =
        phaser_davewm_ClientMessage_mutable_create_window(msg);
    const char* title = "BBC Micro";
    bool full = BbcSessionFullscreen() && g_screen_w > 0 && g_screen_h > 0;
    if (full) {
      g_win_w = g_screen_w;
      g_win_h = g_screen_h;
      g_stride = (uint32_t)g_win_w * 4u;
    } else {
      BbcSessionSetFullscreen(false);
    }
    ComputeViewport();
    phaser_davewm_CreateWindow_set_title(cw, (const uint8_t*)title,
                                         strlen(title));
    phaser_davewm_CreateWindow_set_width(cw, (uint32_t)g_saved_w);
    phaser_davewm_CreateWindow_set_height(cw, (uint32_t)g_saved_h);
    phaser_davewm_CreateWindow_set_x(cw, -1);
    phaser_davewm_CreateWindow_set_y(cw, -1);
    phaser_davewm_CreateWindow_set_client_id(cw, g_wm.client_id);
    phaser_davewm_CreateWindow_set_fullscreen(cw, full);
    phaser_davewm_CreateWindow_free(cw);
    if (!PublishRequest(msg)) {
      phaser_davewm_ClientMessage_free(msg);
      return false;
    }
    phaser_davewm_ClientMessage_free(msg);
    g_wm.window_id = WaitWindow();
    if (g_wm.window_id == 0) {
      fprintf(stderr, "bbc: unable to open the window\n");
      return false;
    }
  }
  (void)SetOwlIcon();
  snprintf(g_shm_name, sizeof(g_shm_name), "/davewm-bbc-%u", g_wm.window_id);
  if (!MakeShm(g_shm_name, (size_t)g_stride * (size_t)g_win_h) ||
      !AttachBuffer()) {
    fprintf(stderr, "bbc: unable to attach the window buffer\n");
    return false;
  }
  return true;
}

static void* AudioThread(void* unused) {
  // Tick generates about 20 ms of audio in a burst. Prime two ticks,
  // then let blocking PCM writes pace playback rather than sleeping on
  // a second clock or padding a partially generated block with silence.
  enum { kBlock = 480, kPrime = 4 * kBlock };
  int16_t mono[kPrime];
  int16_t stereo[2 * kBlock];
  int target = kPrime;
  (void)unused;
  for (;;) {
    int got = 0;
    pthread_mutex_lock(&g_audio_lock);
    while (g_audio_run) {
      got += BbcMachineReadAudio(g_cpu.bbc, mono + got, target - got);
      if (got == target) {
        break;
      }
      pthread_cond_wait(&g_audio_ready, &g_audio_lock);
    }
    pthread_mutex_unlock(&g_audio_lock);
    if (got != target) {
      return NULL;
    }
    for (int offset = 0; offset < target; offset += kBlock) {
      const uint8_t* p = (const uint8_t*)stereo;
      size_t left = sizeof(stereo);
      for (int i = 0; i < kBlock; ++i) {
        stereo[i * 2] = mono[offset + i];
        stereo[i * 2 + 1] = mono[offset + i];
      }
      while (left > 0) {
        ssize_t n = write(g_pcm_fd, p, left);
        if (n < 0 && errno == EINTR) {
          continue;
        }
        if (n <= 0) {
          fprintf(stderr, "bbc: /dev/pcm0 write: %s\n",
                  n < 0 ? strerror(errno) : "no progress");
          return NULL;
        }
        p += n;
        left -= (size_t)n;
      }
    }
    target = kBlock;
  }
}

static void StartAudio(void) {
  g_pcm_fd = open("/dev/pcm0", O_WRONLY);
  if (g_pcm_fd < 0) {
    fprintf(stderr, "bbc: /dev/pcm0: %s\n", strerror(errno));
    return;
  }
  g_audio_run = true;
  int rc = pthread_create(&g_audio_thread, NULL, AudioThread, NULL);
  if (rc != 0) {
    fprintf(stderr, "bbc: audio thread: %s\n", strerror(rc));
    g_audio_run = false;
    close(g_pcm_fd);
    g_pcm_fd = -1;
    return;
  }
  g_audio_started = 1;
}

static void StopAudio(void) {
  if (!g_audio_started) {
    if (g_pcm_fd >= 0) {
      close(g_pcm_fd);
      g_pcm_fd = -1;
    }
    return;
  }
  pthread_mutex_lock(&g_audio_lock);
  g_audio_run = false;
  pthread_cond_signal(&g_audio_ready);
  pthread_mutex_unlock(&g_audio_lock);
  pthread_join(g_audio_thread, NULL);
  g_audio_started = 0;
  if (g_pcm_fd >= 0) {
    close(g_pcm_fd);
    g_pcm_fd = -1;
  }
}

int main(int argc, char** argv) {
  int status = 1;
  uint64_t next;
  int skipped = 0;
  if (!BbcSessionStart(argc, argv, &status)) {
    return status;
  }
  if (!OpenWindow()) {
    BbcSessionFinish();
    return 1;
  }
  StartAudio();
  next = MonoNs();
  while (g_running) {
    phaser_davewm_ServerMessage* msg = NULL;
    while (ReadEvent(&msg, false)) {
      HandleServer(msg);
      phaser_davewm_ServerMessage_free(msg);
    }
    if (!g_running) {
      break;
    }
    {
      uint64_t now = MonoNs();
      if (now >= next) {
        bool behind = now >= next + 20000000ull && skipped < 3;
        Tick(!behind);
        skipped = behind ? skipped + 1 : 0;
        next += 20000000ull;
        if (MonoNs() > next + 100000000ull) {
          next = MonoNs();
        }
      } else {
        struct pollfd pfd;
        uint64_t wait = next - now;
        int timeout = (int)(wait / 1000000ull);
        if (timeout < 1) {
          timeout = 1;
        }
        pfd.fd = g_wm.events.poll_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        (void)poll(&pfd, 1, timeout);
      }
    }
  }
  ReleaseAllKeys();
  StopAudio();
  if (g_wm.window_id != 0) {
    (void)DestroyWindow();
  }
  if (g_pixels != NULL) {
    munmap(g_pixels, g_map_bytes);
  }
  if (g_shm_fd >= 0) {
    close(g_shm_fd);
  }
  if (g_shm_name[0] != '\0') {
    shm_unlink(g_shm_name);
  }
  subspace_subscriber_close(&g_wm.events);
  subspace_publisher_close(&g_wm.requests);
  subspace_client_close(&g_wm.client);
  BbcSessionFinish();
  return 0;
}
