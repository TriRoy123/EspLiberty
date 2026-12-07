#include <Arduino.h>
#include <SPI.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// ============================================================================
// LIBERTY CITY v3  (Vicharak Shrike-Fi / ESP32-S3 + ST7789 240x240)
//  - pedestrian crowds (pooled, throttled AI, adaptive draw range)
//  - bullets fly dead-straight along the reticle line, OBB vehicle hit tests
//  - pedestrians die on car/bullet/melee hit: fall + blood pool
//  - 3-stage collision damage: dents, bumper loss, hood/boot loss
//  - >5 bullet hits: engine fire, explosion after 5 s, charred wreck
//  - GTA III-style HUD (clock, money, hearts, circular radar), rain, Claude
//  Buttons: LEFT/RIGHT steer, ACCEL/DECEL move, INTERACT (35):
//    short press = enter/exit car or attack, hold = cycle weapon / nitro
// ============================================================================

// ============================================================================
// 0. ALL TYPES FIRST
// ============================================================================
typedef int32_t  q16;
typedef uint16_t ang16;                 // 0..65535 = one full turn

enum VehicleModelId : uint8_t {
  VEH_BANSHEE = 0, VEH_BF_INJECTION, VEH_BLISTA, VEH_BOBCAT, VEH_BUS, VEH_CABBIE,
  VEH_COACH, VEH_ESPERANTO, VEH_FLATBED, VEH_IDAHO, VEH_KURUMA, VEH_LANDSTALKER,
  VEH_MANANA, VEH_MOONBEAM, VEH_MR_WHOOPEE, VEH_MR_WONGS, VEH_MULE, VEH_PANLANTIC,
  VEH_PATRIOT, VEH_PERENNIAL, VEH_PONY, VEH_RUMPO, VEH_SECURICAR, VEH_SENTINEL,
  VEH_STALLION, VEH_STRETCH, VEH_TAXI, VEH_TRASHMASTER, VEH_YANKEE,
  VEH_CARTEL_CRUISER, VEH_DIABLO_STALLION, VEH_HOODS_RUMPO_XL, VEH_MAFIA_SENTINEL,
  VEH_TRIAD_FISH_VAN, VEH_YAKUZA_STINGER, VEH_YARDIE_LOBO,
  VEH_AMBULANCE, VEH_BARRACKS_OL, VEH_ENFORCER, VEH_FBI_CAR, VEH_FIRE_TRUCK,
  VEH_POLICE_CAR, VEH_POLICE_MAVERICK, VEH_RHINO_TANK,
  VEH_GHOST, VEH_PREDATOR, VEH_REEFER, VEH_SPEEDER, VEH_DODO, VEH_TRAIN, VEH_AIRTRAIN,
  VEH_COUNT
};

struct VehicleSpec {
  const char* name;
  uint16_t color;
  q16 maxSpeed;     // world units / sec
  q16 accel;        // world units / sec^2
  uint8_t turnRate;
  uint8_t massTier;
};

enum TileKind : uint8_t {
  TILE_WATER = 0, TILE_ROAD = 1, TILE_SIDEWALK = 2, TILE_GRASS = 3, TILE_BUILDING = 4
};

static const int CHUNK_DIM = 8;
static const int ACTIVE_CHUNKS = 9;

struct MapChunk {
  bool active;
  int16_t cx, cy;
  uint8_t kind[CHUNK_DIM][CHUNK_DIM];
  uint8_t heightTier[CHUNK_DIM][CHUNK_DIM];
};

struct WorldCar {
  bool alive;
  VehicleModelId model;
  q16 x, y;
  q16 speed;
  ang16 heading;
  q16 nitro;
  bool nitroSpent;
  // --- damage state ---
  uint8_t hits;          // bullet hits taken
  bool onFire;
  bool wrecked;          // exploded: charred + undrivable
  uint32_t igniteMs;     // time of ignition (reused as explosion time once wrecked)
  uint32_t lastEmitMs;
  uint16_t dmg;          // accumulated collision damage
  uint8_t partsOff;      // bit0 front bumper, bit1 rear bumper, bit2 hood, bit3 boot
  float dent[4];         // crush depth: front(w<0), front(w>0), rear(w<0), rear(w>0)
  // --- explosion launch ---
  float lift, vlift;
  float pitch, roll, pitchV, rollV;
};

enum WeaponId : uint8_t { WPN_FISTS = 0, WPN_BAT, WPN_PISTOL, WPN_SMG, WPN_COUNT };
enum MissionId : uint8_t { MSN_GIVE_ME_LIBERTY = 0, MSN_LUIGIS_GIRLS = 1, MSN_SPANK = 2 };

struct PlayerState {
  q16 x, y;
  q16 speed;
  ang16 heading;
  int16_t health;
  int16_t armor;
  int32_t money;
  bool inCar;
  int8_t activeCarIdx;
  WeaponId weapon;
  int16_t ammo[WPN_COUNT];
  bool owned[WPN_COUNT];
  bool flailing;
  uint32_t flailStartMs;
  bool dead;
  uint32_t deadTimeMs;
  uint32_t flashUntilMs;
  uint32_t swingStartMs;
  bool moving;
};

struct Camera {
  q16 x, y;
  q16 fx, fy, rx, ry;
  ang16 heading;
};

struct Bullet {
  bool alive;
  q16 x, y, vx, vy;
  ang16 hdg;
  uint32_t dieMs;
};

struct Pickup {
  bool active;
  WeaponId w;
  q16 x, y;
  uint32_t respawnMs;
  int16_t ammo;
};

struct Ped {
  uint8_t st;          // 0 free, 1 walking, 2 dead
  uint8_t pal;         // bits0-2 jacket, 3-4 pants, 5-6 skin
  uint8_t spd;         // 0..7 walking speed tier
  uint8_t crosser;     // willing to cross roads
  q16 x, y;
  ang16 hdg;
  uint32_t deadMs;
};

struct Particle {
  bool alive;
  uint8_t kind;        // 0 fire, 1 smoke, 2 spark
  float x, y, z, vx, vy, vz;
  uint32_t born, dieMs;
};

struct Debris {
  bool active, landed;
  uint8_t pad;
  float x, y, z, vx, vy, vz;
  float angVel;
  ang16 hdg;
  uint16_t color;
  float hl, hw, th;
  uint32_t dieMs;
};

enum ItemType : uint8_t { IT_BLDG = 0, IT_CAR, IT_DEALER, IT_DEAD, IT_PLAYER, IT_PICKUP, IT_BULLET,
                          IT_PED, IT_PART, IT_DEBRIS };

struct DrawItem {
  int32_t key;
  uint8_t type;
  int16_t a, b;
  uint8_t h;
};

struct CV { float x, z, h; };

struct Frame {
  float cx, cz;
  float lx, lz;
  float wx, wz;
  float ch, sh;
  float baseH;                          // lift above ground
  float pitch, roll;                    // small-angle tilt (height offset per unit l / w)
  uint8_t fog;
};

struct CarStyle {
  float hl, hw;
  float zLow, zBelt, zRoof;
  float cabFB, cabRB, cabFT, cabRT;
  float taper;
  float wheelR, wheelL;
  uint8_t flags;
};

struct BldgPal { uint16_t wall, trim, win; };

// ============================================================================
// 1. HARDWARE PINS & DISPLAY
// ============================================================================
#define TFT_SCLK     16
#define TFT_MOSI     15
#define TFT_RST      17
#define TFT_DC       18
#define TFT_BLK      45
#define TFT_CS       -1
#define TFT_SPI_HZ   40000000UL
#define TFT_SPI_MODE SPI_MODE3
#define TFT_X_OFFSET 0
#define TFT_Y_OFFSET 0

#define BTN_LEFT     4
#define BTN_RIGHT    34
#define BTN_INTERACT 35
#define BTN_ACCEL    6
#define BTN_DECEL    7

static const int16_t SCREEN_W = 240;
static const int16_t SCREEN_H = 240;
static const int16_t HORIZON_Y = 120;
static const int32_t FOCAL = 120;
static const uint32_t FRAME_BUDGET_US = 45000UL;   // hard target: < 45 ms

static constexpr uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b) {
  return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static const uint16_t COL_WHITE      = 0xFFFF;
static const uint16_t COL_RED        = 0xF800;
static const uint16_t COL_GREEN      = 0x07E0;
static const uint16_t COL_YELLOW     = 0xFFE0;
static const uint16_t COL_WATER      = rgb565(34, 82, 112);
static const uint16_t COL_WATER_DEEP = rgb565(20, 52, 80);
static const uint16_t COL_ROAD       = rgb565(54, 58, 64);      // wet asphalt
static const uint16_t COL_SIDEWALK   = rgb565(122, 124, 122);
static const uint16_t COL_GRASS      = rgb565(48, 74, 52);
static const uint16_t COL_BLDG_BASE  = rgb565(70, 72, 74);
static const uint16_t COL_SKIN       = 0xDC6A;
static const uint16_t COL_JACKET     = rgb565(24, 24, 28);      // Claude: black jacket
static const uint16_t COL_PANTS      = rgb565(72, 82, 48);      // olive cargo pants
static const uint16_t COL_DEALER     = 0xD0A0;
static const uint16_t COL_WAYPOINT   = 0xFFE0;
static const uint16_t COL_NITRO      = 0x07FF;
static const uint16_t COL_SKY_TOP    = rgb565(88, 98, 112);     // overcast
static const uint16_t COL_HAZE       = rgb565(138, 146, 152);
static const uint16_t COL_CHAR       = rgb565(18, 18, 20);      // burnt body
static const uint16_t COL_CHAR2      = rgb565(30, 28, 28);

// ============================================================================
// 2. Q16.16 FIXED POINT + TRIG + COLOR HELPERS
// ============================================================================
static const q16 Q16_ONE = 65536;
static const float INV65536 = 1.0f / 65536.0f;
static const int TRIG_N  = 1024;
static const ang16 ANG_90 = 16384;

static constexpr q16 toQ16(int32_t v)  { return v * 65536; }
static inline int32_t fromQ16(q16 v)   { return v >> 16; }
static inline float fq(q16 v)          { return (float)v * INV65536; }
static inline q16 q16Mul(q16 a, q16 b) { return (q16)(((int64_t)a * (int64_t)b) >> 16); }
static inline q16 q16Div(q16 a, q16 b) {
  if (b == 0) return 0;
  return (q16)((((int64_t)a) << 16) / (int64_t)b);
}
static inline q16 absq(q16 v) { return v < 0 ? -v : v; }

static q16 sinLut[TRIG_N];
static q16 cosLut[TRIG_N];

static void initTrigTables() {
  for (int i = 0; i < TRIG_N; i++) {
    float rad = (2.0f * 3.14159265f * (float)i) / (float)TRIG_N;
    sinLut[i] = (q16)(sinf(rad) * 65536.0f);
    cosLut[i] = (q16)(cosf(rad) * 65536.0f);
  }
}
static inline q16 sinA(ang16 a) { return sinLut[a >> 6]; }
static inline q16 cosA(ang16 a) { return cosLut[a >> 6]; }

static uint32_t rngState = 0x2F6E2B1u;
static inline uint32_t rnd() {
  rngState ^= rngState << 13; rngState ^= rngState >> 17; rngState ^= rngState << 5;
  return rngState;
}

static uint16_t mix565(uint16_t a, uint16_t b, uint8_t t) {
  uint32_t ar = a >> 11, ag = (a >> 5) & 63, ab = a & 31;
  uint32_t br = b >> 11, bg = (b >> 5) & 63, bb = b & 31;
  uint32_t r = (ar * (32 - t) + br * t) >> 5;
  uint32_t g = (ag * (32 - t) + bg * t) >> 5;
  uint32_t bl = (ab * (32 - t) + bb * t) >> 5;
  return (uint16_t)((r << 11) | (g << 5) | bl);
}
static inline uint16_t shade565(uint16_t c) { return (c >> 1) & 0x7BEF; }
static inline uint16_t scale565(uint16_t c, uint8_t k) {
  uint32_t r = ((uint32_t)(c >> 11) * k) >> 5;
  uint32_t g = ((uint32_t)((c >> 5) & 63) * k) >> 5;
  uint32_t b = ((uint32_t)(c & 31) * k) >> 5;
  return (uint16_t)((r << 11) | (g << 5) | b);
}
static inline uint16_t fogC(uint16_t c, uint8_t t) { return t ? mix565(c, COL_HAZE, t) : c; }

// ============================================================================
// 3. VEHICLE ROSTER
// ============================================================================
static const VehicleSpec VEHICLE_ROSTER[VEH_COUNT] = {
  {"Banshee",          0x07FF, toQ16(26), toQ16(18), 5, 2},
  {"BF Injection",     0xFD20, toQ16(20), toQ16(15), 5, 2},
  {"Blista",           0xF81F, toQ16(19), toQ16(13), 5, 1},
  {"Bobcat",           0x9471, toQ16(18), toQ16(12), 4, 2},
  {"Bus",              0xFFE0, toQ16(15), toQ16(8),  3, 3},
  {"Cabbie",           0xFEA0, toQ16(18), toQ16(12), 5, 2},
  {"Coach",            0xCE59, toQ16(16), toQ16(8),  3, 3},
  {"Esperanto",        0x7BEF, toQ16(18), toQ16(12), 4, 2},
  {"Flatbed",          0xA514, toQ16(15), toQ16(9),  3, 3},
  {"Idaho",            0x8410, toQ16(17), toQ16(11), 4, 2},
  {"Kuruma",           0x03EF, toQ16(21), toQ16(14), 5, 2},
  {"Landstalker",      0x6B4D, toQ16(19), toQ16(12), 4, 2},
  {"Manana",           0x5555, toQ16(17), toQ16(11), 5, 1},
  {"Moonbeam",         0x9999, toQ16(16), toQ16(10), 4, 2},
  {"Mr. Whoopee",      0xFC9F, toQ16(15), toQ16(9),  4, 2},
  {"Mr. Wongs",        0x07E0, toQ16(16), toQ16(10), 4, 2},
  {"Mule",             0xDEDB, toQ16(14), toQ16(8),  3, 3},
  {"Panlantic",        0x4A69, toQ16(15), toQ16(9),  4, 2},
  {"Patriot",          0x5B25, toQ16(20), toQ16(13), 4, 3},
  {"Perennial",        0x630C, toQ16(17), toQ16(11), 4, 2},
  {"Pony",             0xBDF7, toQ16(16), toQ16(10), 4, 2},
  {"Rumpo",            0xD69A, toQ16(17), toQ16(11), 4, 2},
  {"Securicar",        0xEF7D, toQ16(17), toQ16(10), 3, 3},
  {"Sentinel",         0x211F, toQ16(20), toQ16(13), 5, 2},
  {"Stallion",         0xF800, toQ16(23), toQ16(16), 5, 2},
  {"Stretch",          0xFFFF, toQ16(17), toQ16(10), 3, 3},
  {"Taxi",             rgb565(198, 208, 44), toQ16(19), toQ16(13), 5, 2},   // GTA III yellow-green cab
  {"Trashmaster",      0x4208, toQ16(13), toQ16(7),  3, 3},
  {"Yankee",           0xFD20, toQ16(15), toQ16(8),  3, 3},
  {"Cartel Cruiser",   0x2945, toQ16(21), toQ16(14), 4, 3},
  {"Diablo Stallion",  0xF980, toQ16(23), toQ16(16), 5, 2},
  {"Hoods Rumpo XL",   0x780F, toQ16(18), toQ16(12), 4, 2},
  {"Mafia Sentinel",   0x18C3, toQ16(21), toQ16(15), 5, 2},
  {"Triad Fish Van",   0x041F, toQ16(16), toQ16(10), 4, 2},
  {"Yakuza Stinger",   rgb565(204, 208, 214), toQ16(25), toQ16(17), 5, 2}, // silver, red trim
  {"Yardie Lobo",      0x07E8, toQ16(20), toQ16(13), 5, 2},
  {"Ambulance",        0xFFFF, toQ16(21), toQ16(14), 4, 2},
  {"Barracks OL",      0x4A22, toQ16(15), toQ16(9),  3, 3},
  {"Enforcer",         0x10A2, toQ16(18), toQ16(11), 4, 3},
  {"FBI Car",          0x1082, toQ16(23), toQ16(16), 5, 2},
  {"Fire Truck",       0xD800, toQ16(17), toQ16(10), 3, 3},
  {"Police Car",       0x03DF, toQ16(22), toQ16(15), 5, 2},
  {"Police Maverick",  0x03FF, toQ16(26), toQ16(16), 5, 2},
  {"Rhino Tank",       0x5286, toQ16(14), toQ16(9),  3, 3},
  {"Ghost",            0x8430, toQ16(18), toQ16(11), 4, 2},
  {"Predator",         0x39DF, toQ16(24), toQ16(16), 5, 2},
  {"Reefer",           0x9C10, toQ16(14), toQ16(8),  3, 2},
  {"Speeder",          0xFFE0, toQ16(27), toQ16(18), 5, 1},
  {"Dodo",             0xEF5D, toQ16(25), toQ16(16), 4, 2},
  {"Train",            0x630C, toQ16(22), toQ16(12), 2, 3},
  {"Airtrain",         0xD69A, toQ16(24), toQ16(14), 2, 3}
};

static const uint8_t CF_LIGHTBAR    = 1;
static const uint8_t CF_TAXI        = 2;
static const uint8_t CF_STRIPE      = 4;
static const uint8_t CF_WHITEDOOR   = 8;
static const uint8_t CF_NOREARGLASS = 16;
static const uint8_t CF_SPOILER     = 32;
static const uint8_t CF_REDTRIM     = 64;

static CarStyle styleFor(VehicleModelId m) {
  //                hl     hw    zLow  zBelt zRoof  cabFB  cabRB  cabFT  cabRT  taper wheelR wheelL flags
  CarStyle sedan = {2.2f, 0.95f, 0.30f, 0.95f, 1.55f, 1.05f, -1.25f, 0.45f, -0.95f, 0.17f, 0.38f, 1.35f, 0};
  CarStyle sport = {2.2f, 1.00f, 0.25f, 0.80f, 1.30f, 0.65f, -1.05f, 0.05f, -0.75f, 0.22f, 0.36f, 1.40f, 0};
  CarStyle van   = {2.3f, 1.00f, 0.32f, 1.05f, 2.05f, 1.55f, -2.30f, 1.30f, -2.30f, 0.05f, 0.38f, 1.40f, CF_NOREARGLASS};
  CarStyle bus   = {3.4f, 1.15f, 0.35f, 0.95f, 2.70f, 3.30f, -3.30f, 3.30f, -3.30f, 0.00f, 0.45f, 2.20f, 0};
  CarStyle suv   = {2.3f, 1.00f, 0.42f, 1.15f, 2.00f, 1.15f, -2.10f, 0.75f, -2.10f, 0.10f, 0.44f, 1.40f, CF_NOREARGLASS};
  switch (m) {
    case VEH_YAKUZA_STINGER:
      sport.flags = CF_SPOILER | CF_REDTRIM; return sport;
    case VEH_BANSHEE: case VEH_STALLION: case VEH_DIABLO_STALLION:
    case VEH_PREDATOR: case VEH_SPEEDER: case VEH_FBI_CAR:
      return sport;
    case VEH_POLICE_CAR:
      sedan.flags = CF_LIGHTBAR | CF_WHITEDOOR; return sedan;
    case VEH_TAXI: case VEH_CABBIE:
      sedan.flags = CF_TAXI; return sedan;
    case VEH_STRETCH:
      sedan.hl = 2.9f; sedan.wheelL = 1.9f; sedan.cabRB = -1.9f; sedan.cabRT = -1.6f; return sedan;
    case VEH_AMBULANCE:
      van.flags = CF_NOREARGLASS | CF_LIGHTBAR | CF_STRIPE; return van;
    case VEH_FIRE_TRUCK: case VEH_ENFORCER:
      van.flags = CF_NOREARGLASS | CF_LIGHTBAR; return van;
    case VEH_RUMPO: case VEH_HOODS_RUMPO_XL: case VEH_MULE: case VEH_TRIAD_FISH_VAN:
    case VEH_SECURICAR: case VEH_PONY: case VEH_MR_WHOOPEE: case VEH_FLATBED:
    case VEH_TRASHMASTER: case VEH_YANKEE: case VEH_BARRACKS_OL:
      return van;
    case VEH_BUS: case VEH_COACH:
      return bus;
    case VEH_PATRIOT: case VEH_LANDSTALKER: case VEH_BOBCAT: case VEH_BF_INJECTION:
      return suv;
    default:
      return sedan;
  }
}

static inline bool styleHasHood(const CarStyle& s) { return (s.hl - s.cabFB) > 0.3f; }
static inline bool styleHasBoot(const CarStyle& s) { return (s.cabRB + s.hl) > 0.3f; }

// ============================================================================
// 4. WORLD: PROCEDURAL TILES + 3x3 TOROIDAL CHUNK CACHE
// ============================================================================
static MapChunk chunkPool[ACTIVE_CHUNKS];
static const int MAX_WORLD_CARS = 12;
static WorldCar worldCars[MAX_WORLD_CARS];

static const int32_t CITY_MIN_X = -48, CITY_MAX_X = 48;
static const int32_t CITY_MIN_Y = -48, CITY_MAX_Y = 48;

static bool waterAtGrid(int32_t gx, int32_t gy) {
  if (gx < CITY_MIN_X || gx > CITY_MAX_X || gy < CITY_MIN_Y || gy > CITY_MAX_Y) return true;
  if ((gx >= 10 && gx <= 13) || (gx <= -15 && gx >= -18)) {
    if (gy != 0 && gy != 16) return true;
  }
  return false;
}

static uint8_t districtAtGrid(int32_t gx) {
  if (gx > 9) return 0;
  if (gx >= -14) return 1;
  return 2;
}
static const char* const DISTRICT_NAME[3] = {"PORTLAND", "STAUNTON ISLAND", "SHORESIDE VALE"};

static inline uint32_t blockHash(int32_t bx, int32_t by) {
  uint32_t h = (uint32_t)bx * 73856093u ^ (uint32_t)by * 19349663u;
  h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15;
  return h;
}

static uint8_t blockHeight(int32_t bx, int32_t by) {
  int32_t g0x = bx * 4 + 1, g0y = by * 4 + 1;
  if (waterAtGrid(g0x, g0y) || waterAtGrid(g0x + 1, g0y) ||
      waterAtGrid(g0x, g0y + 1) || waterAtGrid(g0x + 1, g0y + 1)) return 0;
  uint32_t h = blockHash(bx, by);
  if ((h & 7u) == 0u) return 0;
  uint32_t r = h >> 8;
  switch (districtAtGrid(g0x)) {
    case 0:  return (uint8_t)(10 + r % 13);
    case 1: {
      uint32_t ht = 20 + r % 37;
      if (((h >> 4) & 7u) == 1u) ht += 14;
      return (uint8_t)ht;
    }
    default: return (uint8_t)(7 + r % 4);
  }
}

static uint8_t computeTile(int32_t gx, int32_t gy, uint8_t* outH) {
  uint8_t h = 0, k;
  if (waterAtGrid(gx, gy)) {
    k = TILE_WATER;
  } else if ((gx & 3) == 0 || (gy & 3) == 0) {
    k = TILE_ROAD;
  } else if ((gx & 3) == 3 || (gy & 3) == 3) {
    k = TILE_SIDEWALK;
  } else {
    h = blockHeight(gx >> 2, gy >> 2);
    k = h ? TILE_BUILDING : TILE_GRASS;
  }
  if (outH) *outH = h;
  return k;
}

static inline int slotFor(int32_t cx, int32_t cy) {
  int sx = (int)(((cx % 3) + 3) % 3);
  int sy = (int)(((cy % 3) + 3) % 3);
  return sx + sy * 3;
}

static void populateChunk(int slot, int32_t cx, int32_t cy) {
  MapChunk& ch = chunkPool[slot];
  ch.active = true;
  ch.cx = (int16_t)cx;
  ch.cy = (int16_t)cy;
  for (int ly = 0; ly < CHUNK_DIM; ly++)
    for (int lx = 0; lx < CHUNK_DIM; lx++)
      ch.kind[ly][lx] = computeTile(cx * CHUNK_DIM + lx, cy * CHUNK_DIM + ly, &ch.heightTier[ly][lx]);
}

static void updateChunkStreaming(int32_t ccx, int32_t ccy) {
  for (int oy = -1; oy <= 1; oy++) {
    for (int ox = -1; ox <= 1; ox++) {
      int32_t tx = ccx + ox, ty = ccy + oy;
      int slot = slotFor(tx, ty);
      MapChunk& ch = chunkPool[slot];
      if (!ch.active || ch.cx != tx || ch.cy != ty) populateChunk(slot, tx, ty);
    }
  }
}

static inline uint8_t tileAtGridH(int32_t gx, int32_t gy, uint8_t* outH) {
  int32_t cx = gx >> 3, cy = gy >> 3;
  const MapChunk& ch = chunkPool[slotFor(cx, cy)];
  if (ch.active && ch.cx == cx && ch.cy == cy) {
    int lx = gx & 7, ly = gy & 7;
    if (outH) *outH = ch.heightTier[ly][lx];
    return ch.kind[ly][lx];
  }
  return computeTile(gx, gy, outH);
}
static inline uint8_t tileAtGrid(int32_t gx, int32_t gy) { return tileAtGridH(gx, gy, nullptr); }
static inline int32_t gridOf(q16 w) { return w >> 18; }
static inline uint8_t tileAtWorld(q16 wx, q16 wy) { return tileAtGridH(gridOf(wx), gridOf(wy), nullptr); }
static inline bool blockedForCar(q16 wx, q16 wy) {
  uint8_t t = tileAtWorld(wx, wy);
  return t == TILE_BUILDING || t == TILE_WATER;
}

// ============================================================================
// 5. PLAYER, PEDESTRIANS, EFFECTS, WEAPONS, DAMAGE, MISSIONS
// ============================================================================
static const char* const WPN_NAME[WPN_COUNT]  = {"PUNCH", "BAT", "PISTOL", "SMG"};
static const uint8_t     WPN_RANGE[WPN_COUNT] = {6, 8, 24, 28};

static PlayerState player;
static MissionId currentMission = MSN_GIVE_ME_LIBERTY;
static uint8_t missionStep = 0;
static q16 wpX = toQ16(82), wpY = toQ16(18);
static bool spankDealerAlive = true;
static uint32_t dealerDeadMs = 0;
static const q16 dealerX = toQ16(98);
static const q16 dealerY = toQ16(-46);

static char popupText[24] = "";
static uint32_t popupUntilMs = 0;
static void showPopup(const char* s) {
  strncpy(popupText, s, sizeof(popupText) - 1);
  popupText[sizeof(popupText) - 1] = 0;
  popupUntilMs = millis() + 3200UL;
}

static const int MAX_BULLETS = 8;
static Bullet bullets[MAX_BULLETS];
static const int NUM_PICKUPS = 2;
static Pickup pickups[NUM_PICKUPS];

static void respawnPlayer() {
  player.x = toQ16(66);
  player.y = toQ16(6);
  player.speed = 0;
  player.heading = 0;
  player.health = 100;
  player.inCar = false;
  player.activeCarIdx = -1;
  player.flailing = false;
  player.dead = false;
}

static void killPlayer(uint32_t nowMs) {
  player.health = 0;
  player.dead = true;
  player.deadTimeMs = nowMs;
}

static void damagePlayer(int amt, uint32_t nowMs) {
  if (player.dead || amt <= 0) return;
  if (player.armor > 0) {
    int a = amt < player.armor ? amt : player.armor;
    player.armor -= (int16_t)a;
    amt -= a;
  }
  player.health -= (int16_t)amt;
  if (player.health <= 0) killPlayer(nowMs);
}

// ---- particles (fire / smoke / sparks): small pool, projected sprites ----
static const int MAX_PARTS = 28;
static Particle parts[MAX_PARTS];

static void spawnPart(uint8_t kind, float x, float y, float z, float vx, float vy, float vz,
                      uint32_t lifeMs, uint32_t nowMs) {
  for (int i = 0; i < MAX_PARTS; i++) {
    if (parts[i].alive) continue;
    Particle& p = parts[i];
    p.alive = true; p.kind = kind;
    p.x = x; p.y = y; p.z = z; p.vx = vx; p.vy = vy; p.vz = vz;
    p.born = nowMs; p.dieMs = nowMs + lifeMs;
    return;
  }
}

static void updateParts(float dt, uint32_t nowMs) {
  for (int i = 0; i < MAX_PARTS; i++) {
    Particle& p = parts[i];
    if (!p.alive) continue;
    if (nowMs >= p.dieMs || p.z < -0.2f) { p.alive = false; continue; }
    p.x += p.vx * dt; p.y += p.vy * dt; p.z += p.vz * dt;
    if (p.kind == 1) { p.vx *= 0.97f; p.vy *= 0.97f; }
    else if (p.kind == 0) { p.vz -= 2.0f * dt; }
    else { p.vz -= 14.0f * dt; }
  }
}

// ---- debris (detached bumpers / hoods / boots) ----
static const int MAX_DEBRIS = 8;
static Debris debris[MAX_DEBRIS];

static void spawnDebris(const WorldCar& c, float l, float z, float hl, float hw, float th,
                        uint16_t col, float fwdSign, uint32_t nowMs) {
  int slot = -1;
  uint32_t oldest = 0xFFFFFFFFu;
  for (int i = 0; i < MAX_DEBRIS; i++) {
    if (!debris[i].active) { slot = i; break; }
    if (debris[i].dieMs < oldest) { oldest = debris[i].dieMs; slot = i; }
  }
  Debris& d = debris[slot];
  float ch = fq(cosA(c.heading)), sh = fq(sinA(c.heading));
  float side = (rnd() & 1) ? 1.0f : -1.0f;
  float sp = 3.0f + (float)(rnd() & 7) * 0.4f;
  d.active = true; d.landed = false;
  d.x = fq(c.x) + ch * l; d.y = fq(c.y) + sh * l;
  d.z = c.lift + z;
  d.vx = ch * sp * fwdSign - sh * side * 2.0f;
  d.vy = sh * sp * fwdSign + ch * side * 2.0f;
  d.vz = 5.0f + (float)(rnd() & 7) * 0.4f;
  d.hdg = c.heading;
  d.angVel = side * (8000.0f + (float)(rnd() & 7) * 2500.0f);
  d.color = col; d.hl = hl; d.hw = hw; d.th = th;
  d.dieMs = nowMs + 25000UL;
}

static void updateDebris(float dt, uint32_t nowMs) {
  for (int i = 0; i < MAX_DEBRIS; i++) {
    Debris& d = debris[i];
    if (!d.active) continue;
    if (nowMs >= d.dieMs) { d.active = false; continue; }
    if (d.landed) continue;
    d.vz -= 20.0f * dt;
    float nx = d.x + d.vx * dt, ny = d.y + d.vy * dt;
    if (tileAtWorld((q16)(nx * 65536.0f), (q16)(ny * 65536.0f)) == TILE_BUILDING) {
      d.vx *= -0.3f; d.vy *= -0.3f;
    } else { d.x = nx; d.y = ny; }
    d.z += d.vz * dt;
    d.hdg = (ang16)((int32_t)d.hdg + (int32_t)(d.angVel * dt));
    float floorZ = d.th * 0.5f;
    if (d.z <= floorZ) {
      d.z = floorZ;
      if (d.vz < -1.5f) { d.vz = -d.vz * 0.35f; d.vx *= 0.6f; d.vy *= 0.6f; d.angVel *= 0.6f; }
      else { d.vz = 0; d.vx = d.vy = 0; d.angVel = 0; d.landed = true; }
    }
  }
}

// ---- pedestrians ----
#ifndef MAX_PEDS
#define MAX_PEDS 48
#endif
static Ped peds[MAX_PEDS];

static const uint16_t PED_JACKET[8] = {
  rgb565(150, 40, 40), rgb565(40, 80, 150), rgb565(200, 180, 60), rgb565(60, 120, 70),
  rgb565(120, 120, 126), rgb565(170, 90, 140), rgb565(220, 220, 225), rgb565(90, 60, 40)
};
static const uint16_t PED_PANTS[4] = {
  rgb565(40, 44, 70), rgb565(30, 30, 34), rgb565(90, 80, 60), rgb565(60, 70, 90)
};
static const uint16_t PED_SKIN[4] = {
  0xDC6A, rgb565(190, 140, 100), rgb565(120, 84, 60), 0xDC6A
};

static bool pedTrySpawn(Ped& p, float dmin, float dspan) {
  for (int a = 0; a < 2; a++) {
    float ang = (float)(rnd() & 1023) * (6.2831853f / 1024.0f);
    float d = dmin + (float)(rnd() % (uint32_t)dspan);
    q16 x = player.x + (q16)(cosf(ang) * d * 65536.0f);
    q16 y = player.y + (q16)(sinf(ang) * d * 65536.0f);
    if (tileAtWorld(x, y) != TILE_SIDEWALK) continue;
    int32_t gx = gridOf(x), gy = gridOf(y);
    bool hor = ((gy & 3) == 3), ver = ((gx & 3) == 3);
    bool alongX = hor && (!ver || (rnd() & 1));
    p.st = 1;
    p.x = x; p.y = y;
    p.hdg = alongX ? ((rnd() & 1) ? 0 : 32768) : ((rnd() & 1) ? 16384 : 49152);
    p.pal = (uint8_t)(rnd() & 0x7F);
    p.spd = (uint8_t)(rnd() & 7);
    p.crosser = (uint8_t)(rnd() & 1);
    p.deadMs = 0;
    return true;
  }
  return false;
}

// Throttled AI: peds within 28 units tick every frame, farther ones every 4th
// frame with 4x dt. Free slots are refilled at most 3 per frame.
static void updatePeds(q16 dt, uint32_t nowMs, uint32_t frameNo) {
  int spawnBudget = 3;
  for (int i = 0; i < MAX_PEDS; i++) {
    Ped& p = peds[i];
    if (p.st == 0) {
      if (spawnBudget > 0) { spawnBudget--; pedTrySpawn(p, 26.0f, 36.0f); }
      continue;
    }
    int32_t dx = fromQ16(p.x - player.x), dy = fromQ16(p.y - player.y);
    int32_t d2 = dx * dx + dy * dy;
    if (p.st == 2) {
      if (nowMs - p.deadMs > 12000UL || d2 > 6400) p.st = 0;
      continue;
    }
    if (d2 > 4900) { p.st = 0; continue; }
    q16 sdt = dt;
    if (d2 > 28 * 28) {
      if (((frameNo + (uint32_t)i) & 3u) != 0) continue;
      sdt = dt << 2;
    }
    q16 spd = toQ16(2) + (q16)p.spd * 12000;
    q16 stepLen = q16Mul(spd, sdt);
    q16 c = cosA(p.hdg), s = sinA(p.hdg);
    q16 nx = p.x + q16Mul(c, stepLen), ny = p.y + q16Mul(s, stepLen);
    q16 ax = nx + (c >> 1), ay = ny + (s >> 1);
    uint8_t cur = tileAtWorld(p.x, p.y);
    uint8_t ahead = tileAtWorld(ax, ay);
    bool ok = (ahead == TILE_SIDEWALK) || (ahead == TILE_ROAD && (cur == TILE_ROAD || p.crosser));
    if (ok) { p.x = nx; p.y = ny; }
    else {
      uint32_t r = rnd();
      if ((r & 7u) == 0) p.hdg += 32768;
      else if (r & 1u)   p.hdg += 16384;
      else               p.hdg += 49152;
    }
  }
}

static void killPed(Ped& p, uint32_t nowMs) {
  if (p.st != 1) return;
  p.st = 2;
  p.deadMs = nowMs;
  p.hdg = (ang16)(p.hdg + (rnd() & 0x3FFF));
}

// Instant kill when a moving player-driven car overlaps a pedestrian (OBB test).
static void pedsHitByCar(const WorldCar& car, uint32_t nowMs) {
  const CarStyle s = styleFor(car.model);
  float ch = fq(cosA(car.heading)), sh = fq(sinA(car.heading));
  for (int i = 0; i < MAX_PEDS; i++) {
    Ped& p = peds[i];
    if (p.st != 1) continue;
    int32_t dx = fromQ16(p.x - car.x), dy = fromQ16(p.y - car.y);
    if (abs(dx) > 6 || abs(dy) > 6) continue;
    float fx = fq(p.x - car.x), fy = fq(p.y - car.y);
    float l = fx * ch + fy * sh, w = -fx * sh + fy * ch;
    if (fabsf(l) < s.hl + 0.5f && fabsf(w) < s.hw + 0.5f) killPed(p, nowMs);
  }
}

static void pedsInCone(int32_t range, uint32_t nowMs) {
  for (int i = 0; i < MAX_PEDS; i++) {
    Ped& p = peds[i];
    if (p.st != 1) continue;
    int32_t dx = fromQ16(p.x - player.x), dy = fromQ16(p.y - player.y);
    if (abs(dx) >= range || abs(dy) >= range) continue;
    int64_t dot = (int64_t)dx * cosA(player.heading) + (int64_t)dy * sinA(player.heading);
    if (dot >= 0) killPed(p, nowMs);
  }
}

static bool bulletHitPed(const Bullet& b, uint32_t nowMs) {
  for (int i = 0; i < MAX_PEDS; i++) {
    Ped& p = peds[i];
    if (p.st != 1) continue;
    if (absq(b.x - p.x) < 52428 && absq(b.y - p.y) < 52428) { killPed(p, nowMs); return true; }
  }
  return false;
}

// ---- vehicle hit detection (oriented bounding box in the car's local frame) ----
static bool bulletHitCar(const Bullet& b, uint32_t nowMs) {
  for (int i = 0; i < MAX_WORLD_CARS; i++) {
    WorldCar& c = worldCars[i];
    if (!c.alive) continue;
    int32_t dx = fromQ16(b.x - c.x), dy = fromQ16(b.y - c.y);
    if (abs(dx) > 6 || abs(dy) > 6) continue;
    const CarStyle s = styleFor(c.model);
    float fx = fq(b.x - c.x), fy = fq(b.y - c.y);
    float ch = fq(cosA(c.heading)), sh = fq(sinA(c.heading));
    float l = fx * ch + fy * sh, w = -fx * sh + fy * ch;
    if (fabsf(l) < s.hl + 0.2f && fabsf(w) < s.hw + 0.1f) {
      if (!c.wrecked) {
        if (c.hits < 255) c.hits++;
        spawnPart(2, fq(b.x), fq(b.y), 1.2f, 0.0f, 0.0f, 3.0f, 220, nowMs);
        if (c.hits > 5 && !c.onFire) { c.onFire = true; c.igniteMs = nowMs; c.lastEmitMs = 0; }
      }
      return true;
    }
  }
  return false;
}

// ---- missions ----
static void syncMissionWaypoint() {
  if (currentMission == MSN_GIVE_ME_LIBERTY) {
    if (missionStep == 0) { wpX = toQ16(82); wpY = toQ16(18); }
    else                  { wpX = toQ16(98); wpY = toQ16(18); }
  } else if (currentMission == MSN_LUIGIS_GIRLS) {
    if (missionStep == 0) { wpX = toQ16(66); wpY = toQ16(50); }
    else                  { wpX = toQ16(98); wpY = toQ16(18); }
  } else {
    if (missionStep == 0)      { wpX = toQ16(82); wpY = toQ16(34); }
    else if (missionStep == 1) { wpX = dealerX;   wpY = dealerY;   }
    else if (missionStep == 2) { wpX = toQ16(98); wpY = toQ16(2);  }
    else                       { wpX = toQ16(66); wpY = toQ16(34); }
  }
}

static void advanceMission() {
  if (abs(fromQ16(player.x - wpX)) >= 6 || abs(fromQ16(player.y - wpY)) >= 6) return;
  if (currentMission == MSN_GIVE_ME_LIBERTY) {
    if (missionStep == 0) { missionStep = 1; player.money += 100; }
    else { currentMission = MSN_LUIGIS_GIRLS; missionStep = 0; player.money += 500; }
  } else if (currentMission == MSN_LUIGIS_GIRLS) {
    if (missionStep == 0) { missionStep = 1; player.money += 100; }
    else { currentMission = MSN_SPANK; missionStep = 0; player.money += 500; player.armor = 100; }
  } else {
    if (missionStep == 0) {
      player.owned[WPN_BAT] = true;
      player.ammo[WPN_BAT] += 25;
      player.weapon = WPN_BAT;
      showPopup("BASEBALL BAT");
      missionStep = 1;
    }
    else if (missionStep == 1 && !spankDealerAlive) { missionStep = 2; player.money += 250; }
    else if (missionStep == 2)                      { player.health = 100; missionStep = 3; }
    else if (missionStep == 3)                      { currentMission = MSN_GIVE_ME_LIBERTY; missionStep = 0; spankDealerAlive = true; player.money += 1000; }
    else return;
  }
  syncMissionWaypoint();
}

static void killDealer(uint32_t nowMs) {
  if (spankDealerAlive) { spankDealerAlive = false; dealerDeadMs = nowMs; }
}

static void cycleWeapon() {
  for (int k = 1; k <= WPN_COUNT; k++) {
    WeaponId w = (WeaponId)(((int)player.weapon + k) % WPN_COUNT);
    if (player.owned[w]) { player.weapon = w; return; }
  }
}

// Bullets start ON the aim line (player centre line = camera centre line), at a fixed
// gun height, and travel exactly along the heading. No lateral offset, no vertical drift.
static void spawnBullet(WeaponId w, int s, uint32_t nowMs) {
  for (int i = 0; i < MAX_BULLETS; i++) {
    if (bullets[i].alive) continue;
    q16 c = cosA(player.heading), sn = sinA(player.heading);
    q16 fwd = (q16)((1.2f + 1.4f * (float)s) * 65536.0f);
    Bullet& b = bullets[i];
    b.alive = true;
    b.x = player.x + q16Mul(c, fwd);
    b.y = player.y + q16Mul(sn, fwd);
    b.vx = q16Mul(c,  toQ16(70));
    b.vy = q16Mul(sn, toQ16(70));
    b.hdg = player.heading;
    b.dieMs = nowMs + (w == WPN_SMG ? 400UL : 350UL);
    return;
  }
}

static void fireWeapon(uint32_t nowMs) {
  WeaponId w = player.weapon;
  if (w == WPN_FISTS || w == WPN_BAT) {
    if (w == WPN_BAT) {
      if (player.ammo[WPN_BAT] <= 0) return;
      player.ammo[WPN_BAT]--;
    }
    player.swingStartMs = nowMs;
    pedsInCone(WPN_RANGE[w] - 3, nowMs);
    if (!spankDealerAlive) return;
    int32_t dx = fromQ16(dealerX - player.x);
    int32_t dy = fromQ16(dealerY - player.y);
    int32_t r = WPN_RANGE[w];
    if (abs(dx) < r && abs(dy) < r) {
      int64_t dot = (int64_t)dx * cosA(player.heading) + (int64_t)dy * sinA(player.heading);
      if (dot >= 0) killDealer(nowMs);
    }
    return;
  }
  int16_t& ammo = player.ammo[w];
  if (ammo <= 0) return;
  player.flashUntilMs = nowMs + 90;
  int shots = (w == WPN_SMG) ? 3 : 1;
  for (int s = 0; s < shots; s++) {
    if (ammo <= 0) break;
    ammo--;
    spawnBullet(w, s, nowMs);
  }
}

static void updateBullets(q16 dt, uint32_t nowMs) {
  for (int i = 0; i < MAX_BULLETS; i++) {
    Bullet& b = bullets[i];
    if (!b.alive) continue;
    if (nowMs >= b.dieMs) { b.alive = false; continue; }
    q16 stepLen = q16Mul(toQ16(70), dt);
    int n = fromQ16(stepLen) + 1;                       // <= ~1 unit per sub-step: no tunnelling
    q16 sx = q16Mul(b.vx, dt) / n, sy = q16Mul(b.vy, dt) / n;
    for (int k = 0; k < n && b.alive; k++) {
      b.x += sx; b.y += sy;
      if (tileAtWorld(b.x, b.y) == TILE_BUILDING) { b.alive = false; break; }
      if (bulletHitCar(b, nowMs)) { b.alive = false; break; }
      if (bulletHitPed(b, nowMs)) { b.alive = false; break; }
      if (spankDealerAlive) {
        float ddx = fq(b.x - dealerX), ddy = fq(b.y - dealerY);
        if (fabsf(ddx) < 1.4f && fabsf(ddy) < 1.4f) { killDealer(nowMs); b.alive = false; break; }
      }
    }
  }
}

static void updatePickups(uint32_t nowMs) {
  for (int i = 0; i < NUM_PICKUPS; i++) {
    Pickup& p = pickups[i];
    if (!p.active) { if (nowMs >= p.respawnMs) p.active = true; continue; }
    if (player.inCar || player.dead) continue;
    if (abs(fromQ16(player.x - p.x)) < 3 && abs(fromQ16(player.y - p.y)) < 3) {
      p.active = false;
      p.respawnMs = nowMs + 30000UL;
      player.owned[p.w] = true;
      player.ammo[p.w] += p.ammo;
      player.weapon = p.w;
      showPopup(WPN_NAME[p.w]);
    }
  }
}

static int8_t findNearbyCarIdx(q16 px, q16 py, int32_t maxUnits) {
  int8_t best = -1;
  int32_t bestD2 = maxUnits * maxUnits + 1;
  for (int i = 0; i < MAX_WORLD_CARS; i++) {
    if (!worldCars[i].alive || worldCars[i].wrecked) continue;
    int32_t dx = fromQ16(worldCars[i].x - px);
    int32_t dy = fromQ16(worldCars[i].y - py);
    if (abs(dx) > maxUnits || abs(dy) > maxUnits) continue;
    int32_t d2 = dx * dx + dy * dy;
    if (d2 < bestD2) { bestD2 = d2; best = (int8_t)i; }
  }
  return best;
}

static bool tryExitCar() {
  WorldCar& car = worldCars[player.activeCarIdx];
  for (int side = 0; side < 2; side++) {
    ang16 a = (ang16)(car.heading + (side == 0 ? 16384 : 49152));
    q16 nx = car.x + cosA(a) * 3;
    q16 ny = car.y + sinA(a) * 3;
    uint8_t t = tileAtWorld(nx, ny);
    if (t != TILE_BUILDING && t != TILE_WATER) {
      player.x = nx; player.y = ny;
      player.inCar = false;
      player.activeCarIdx = -1;
      car.speed = 0;
      return true;
    }
  }
  return false;
}

// ---- progressive collision damage ----
// Stage 1 (impact >= 5):  dent the hull vertices at the impact corner.
// Stage 2 (impact >= 12 or accumulated damage >= 40): bumper at the impacted end falls off.
// Stage 3 (impact >= 17 or accumulated damage >= 85): hood (front hit) / boot (rear hit) falls off.
// At most one new part detaches per collision, so damage builds up over several hits.
static void detachPart(WorldCar& c, uint8_t bit, uint32_t nowMs) {
  const CarStyle s = styleFor(c.model);
  const VehicleSpec& sp = VEHICLE_ROSTER[c.model];
  uint16_t col = c.wrecked ? COL_CHAR : sp.color;
  uint16_t bumpCol = c.wrecked ? COL_CHAR2 : ((s.flags & CF_REDTRIM) ? rgb565(176, 32, 40) : rgb565(72, 74, 80));
  c.partsOff |= bit;
  if (bit == 1)      spawnDebris(c,  s.hl + 0.03f, s.zLow + 0.15f, 0.09f, s.hw - 0.04f, 0.28f, bumpCol,  1.0f, nowMs);
  else if (bit == 2) spawnDebris(c, -s.hl - 0.03f, s.zLow + 0.15f, 0.09f, s.hw - 0.04f, 0.28f, bumpCol, -1.0f, nowMs);
  else if (bit == 4) spawnDebris(c, (s.cabFB + s.hl) * 0.5f, s.zBelt + 0.04f, (s.hl - s.cabFB) * 0.5f, s.hw - 0.08f, 0.07f, col,  1.0f, nowMs);
  else               spawnDebris(c, (s.cabRB - s.hl) * 0.5f, s.zBelt + 0.04f, (s.cabRB + s.hl) * 0.5f, s.hw - 0.08f, 0.07f, col, -1.0f, nowMs);
}

static void applyCollisionDamage(WorldCar& c, int32_t impact, bool forward, bool leftHit, bool rightHit, uint32_t nowMs) {
  if (impact < 5 || c.wrecked) return;
  float d = (float)impact * 0.022f;
  int base = forward ? 0 : 2;
  if (leftHit && !rightHit)      { c.dent[base] += d;        c.dent[base + 1] += d * 0.3f; }
  else if (rightHit && !leftHit) { c.dent[base + 1] += d;    c.dent[base] += d * 0.3f; }
  else                           { c.dent[base] += d * 0.8f; c.dent[base + 1] += d * 0.8f; }
  for (int i = 0; i < 4; i++) if (c.dent[i] > 0.7f) c.dent[i] = 0.7f;
  uint32_t add = (uint32_t)(impact * impact) / 6u;
  c.dmg = (uint16_t)((c.dmg + add > 60000u) ? 60000u : (c.dmg + add));

  const CarStyle s = styleFor(c.model);
  uint8_t bumper = forward ? 1 : 2;
  uint8_t panel  = forward ? 4 : 8;
  uint8_t other  = forward ? 8 : 4;
  bool bumperTrig = (impact >= 12) || (c.dmg >= 40);
  bool panelTrig  = (impact >= 17) || (c.dmg >= 85);
  if (!(c.partsOff & bumper) && bumperTrig) {
    detachPart(c, bumper, nowMs);
  } else if (panelTrig) {
    bool hasP = forward ? styleHasHood(s) : styleHasBoot(s);
    bool hasO = forward ? styleHasBoot(s) : styleHasHood(s);
    if (!(c.partsOff & panel) && hasP)      detachPart(c, panel, nowMs);
    else if (!(c.partsOff & other) && hasO) detachPart(c, other, nowMs);
  }
}

// ---- bullet-damage fire + explosion ----
static void explodeCar(int idx, uint32_t nowMs) {
  WorldCar& c = worldCars[idx];
  c.wrecked = true;
  c.onFire = false;
  c.igniteMs = nowMs;           // reused as explosion time (smoke lingers 20 s)
  c.speed = 0;
  c.lift = 0.02f;
  c.vlift = 9.0f;
  c.rollV  = ((rnd() & 1) ? 2.5f : -2.5f);
  c.pitchV = ((rnd() & 1) ? 1.2f : -1.2f);
  float cx = fq(c.x), cy = fq(c.y);
  for (int k = 0; k < 14; k++) {
    float a = (float)(rnd() & 1023) * (6.2831853f / 1024.0f);
    float sp = 2.0f + (float)(rnd() & 7) * 0.7f;
    spawnPart(0, cx, cy, 0.8f, cosf(a) * sp, sinf(a) * sp, 3.0f + (float)(rnd() & 7) * 0.8f, 700, nowMs);
  }
  for (int k = 0; k < 6; k++) {
    float a = (float)(rnd() & 1023) * (6.2831853f / 1024.0f);
    spawnPart(1, cx, cy, 1.5f, cosf(a) * 1.2f, sinf(a) * 1.2f, 3.0f, 1400, nowMs);
  }
  for (int i = 0; i < MAX_PEDS; i++) {
    Ped& p = peds[i];
    if (p.st != 1) continue;
    if (abs(fromQ16(p.x - c.x)) < 7 && abs(fromQ16(p.y - c.y)) < 7) killPed(p, nowMs);
  }
  if (player.inCar && player.activeCarIdx == idx) {
    if (!tryExitCar()) {
      player.inCar = false; player.activeCarIdx = -1;
      player.x = c.x; player.y = c.y;
    }
    damagePlayer(50, nowMs);
  } else if (!player.inCar && abs(fromQ16(player.x - c.x)) < 6 && abs(fromQ16(player.y - c.y)) < 6) {
    damagePlayer(35, nowMs);
  }
}

static void updateCars(float dt, uint32_t nowMs, bool allowFx) {
  for (int i = 0; i < MAX_WORLD_CARS; i++) {
    WorldCar& c = worldCars[i];
    if (!c.alive) continue;

    // fire -> explosion after 5 s
    if (c.onFire && !c.wrecked && nowMs - c.igniteMs >= 5000UL) { explodeCar(i, nowMs); continue; }

    bool burning = c.onFire && !c.wrecked;
    bool smoldering = c.wrecked && (nowMs - c.igniteMs < 20000UL);
    if ((burning || smoldering) && allowFx && nowMs - c.lastEmitMs >= (burning ? 70UL : 220UL)) {
      c.lastEmitMs = nowMs;
      const CarStyle s = styleFor(c.model);
      float ch = fq(cosA(c.heading)), sh = fq(sinA(c.heading));
      float l = s.hl * 0.6f + (float)((int)(rnd() & 7) - 4) * 0.08f;
      float px = fq(c.x) + ch * l, py = fq(c.y) + sh * l;
      float pz = c.lift + s.zBelt + 0.1f;
      float jx = (float)((int)(rnd() & 7) - 4) * 0.15f, jy = (float)((int)(rnd() & 7) - 4) * 0.15f;
      if (burning) {
        spawnPart(0, px, py, pz, jx, jy, 2.5f, 450, nowMs);
        if (rnd() & 1) spawnPart(1, px, py, pz + 0.3f, jx * 0.5f, jy * 0.5f, 3.5f, 1000, nowMs);
      } else {
        spawnPart(1, px, py, pz, jx * 0.4f, jy * 0.4f, 3.0f, 1200, nowMs);
        if ((rnd() & 3) == 0) spawnPart(0, px, py, pz, jx * 0.3f, jy * 0.3f, 1.6f, 350, nowMs);
      }
    }

    // launch physics after the explosion (a little air + tumble)
    if (c.lift > 0.0f || c.vlift != 0.0f) {
      c.vlift -= 22.0f * dt;
      c.lift += c.vlift * dt;
      c.roll += c.rollV * dt;
      c.pitch += c.pitchV * dt;
      if (c.roll > 0.6f) c.roll = 0.6f;   if (c.roll < -0.6f) c.roll = -0.6f;
      if (c.pitch > 0.6f) c.pitch = 0.6f; if (c.pitch < -0.6f) c.pitch = -0.6f;
      if (c.lift <= 0.0f) {
        c.lift = 0.0f;
        if (c.vlift < -2.0f) {
          c.vlift = -c.vlift * 0.3f;
          c.rollV *= -0.3f; c.pitchV *= -0.3f;
          c.roll *= 0.4f;   c.pitch *= 0.4f;
        } else {
          c.vlift = 0.0f; c.roll = c.pitch = c.rollV = c.pitchV = 0.0f;
        }
      }
    }
  }
}

// ============================================================================
// 6. GPIO 35: SHORT PRESS = ENTER/EXIT/ATTACK, HOLD = WEAPON CYCLE / NITRO
// ============================================================================
static const uint32_t HOLD_THRESHOLD_MS = 420;
static bool btnPrev = false;
static uint32_t btnPressMs = 0;
static bool btnHoldHandled = false;
static bool nitroActive = false;

static void stepInteractButton(uint32_t nowMs, q16 dt) {
  bool pressed = (digitalRead(BTN_INTERACT) == LOW);
  if (player.dead || player.flailing) {
    nitroActive = false;
    btnPrev = pressed;
    return;
  }

  if (pressed && !btnPrev) {
    btnPressMs = nowMs;
    btnHoldHandled = false;
    nitroActive = false;
  }

  if (pressed && !btnHoldHandled && (nowMs - btnPressMs >= HOLD_THRESHOLD_MS)) {
    btnHoldHandled = true;
    if (!player.inCar) {
      cycleWeapon();
    } else if (player.activeCarIdx >= 0) {
      WorldCar& car = worldCars[player.activeCarIdx];
      if (!car.nitroSpent && car.nitro > 0) nitroActive = true;
    }
  }

  if (pressed && player.inCar && nitroActive && player.activeCarIdx >= 0) {
    WorldCar& car = worldCars[player.activeCarIdx];
    q16 drain = (q16)(((int64_t)toQ16(90) * dt) >> 16);
    if (car.nitro > drain) {
      car.nitro -= drain;
      car.speed += q16Mul(toQ16(28), dt);
    } else {
      car.nitro = 0;
      car.nitroSpent = true;
      nitroActive = false;
    }
  }

  if (!pressed && btnPrev) {
    uint32_t held = nowMs - btnPressMs;
    if (nitroActive && player.inCar && player.activeCarIdx >= 0) {
      worldCars[player.activeCarIdx].nitroSpent = true;
      nitroActive = false;
    } else if (held < HOLD_THRESHOLD_MS && !btnHoldHandled) {
      if (player.inCar) {
        tryExitCar();
      } else {
        int8_t idx = findNearbyCarIdx(player.x, player.y, 5);
        if (idx >= 0) {
          player.inCar = true;
          player.activeCarIdx = idx;
          player.speed = 0;
          worldCars[idx].nitro = toQ16(100);
          worldCars[idx].nitroSpent = false;
        } else {
          fireWeapon(nowMs);
        }
      }
    }
  }
  btnPrev = pressed;
}

// ============================================================================
// 7. FRAMEBUFFER, FONT, ST7789
// ============================================================================
static uint16_t frameBuf[SCREEN_W * SCREEN_H] __attribute__((aligned(4)));

static void fillRectBuf(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t c) {
  if (w <= 0 || h <= 0) return;
  if (x < 0) { w += x; x = 0; }
  if (y < 0) { h += y; y = 0; }
  if (x + w > SCREEN_W) w = SCREEN_W - x;
  if (y + h > SCREEN_H) h = SCREEN_H - y;
  if (w <= 0 || h <= 0) return;
  for (int16_t row = y; row < y + h; row++) {
    uint16_t* dst = &frameBuf[(int32_t)row * SCREEN_W + x];
    for (int16_t col = 0; col < w; col++) dst[col] = c;
  }
}

// checkerboard fill: cheap fake transparency for smoke
static void fillRectDither(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t c) {
  for (int16_t row = 0; row < h; row++) {
    int16_t yy = y + row;
    if (yy < 0 || yy >= SCREEN_H) continue;
    for (int16_t col = (row & 1); col < w; col += 2) {
      int16_t xx = x + col;
      if (xx < 0 || xx >= SCREEN_W) continue;
      frameBuf[(int32_t)yy * SCREEN_W + xx] = c;
    }
  }
}

// 5x7 font: 0-9, A-Z, ':', '-', '.', '/', blank, '$'
static const uint8_t FONT[42][7] = {
  {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},
  {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}, {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E},
  {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},
  {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, {0x1F,0x01,0x02,0x04,0x08,0x08,0x08},
  {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C},
  {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}, {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}, // A B
  {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}, {0x1E,0x11,0x11,0x11,0x11,0x11,0x1E}, // C D
  {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}, {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}, // E F
  {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}, {0x11,0x11,0x11,0x1F,0x11,0x11,0x11}, // G H
  {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}, {0x07,0x02,0x02,0x02,0x02,0x12,0x0C}, // I J
  {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, {0x10,0x10,0x10,0x10,0x10,0x10,0x1F}, // K L
  {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}, {0x11,0x11,0x19,0x15,0x13,0x11,0x11}, // M N
  {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}, {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}, // O P
  {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}, {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}, // Q R
  {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}, {0x1F,0x04,0x04,0x04,0x04,0x04,0x04}, // S T
  {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}, {0x11,0x11,0x11,0x11,0x11,0x0A,0x04}, // U V
  {0x11,0x11,0x11,0x15,0x15,0x15,0x0A}, {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}, // W X
  {0x11,0x11,0x0A,0x04,0x04,0x04,0x04}, {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}, // Y Z
  {0x00,0x04,0x04,0x00,0x04,0x04,0x00}, {0x00,0x00,0x00,0x1F,0x00,0x00,0x00}, // : -
  {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}, {0x01,0x02,0x02,0x04,0x08,0x08,0x10}, // . /
  {0x00,0x00,0x00,0x00,0x00,0x00,0x00},
  {0x04,0x0F,0x14,0x0E,0x05,0x1E,0x04}                                          // $
};

static const uint8_t* glyphFor(char ch) {
  if (ch >= '0' && ch <= '9') return FONT[ch - '0'];
  if (ch >= 'A' && ch <= 'Z') return FONT[10 + ch - 'A'];
  switch (ch) {
    case ':': return FONT[36];
    case '-': return FONT[37];
    case '.': return FONT[38];
    case '/': return FONT[39];
    case '$': return FONT[41];
    default:  return FONT[40];
  }
}

static void drawText(int16_t x, int16_t y, const char* txt, uint16_t fg, uint8_t scale) {
  while (*txt) {
    const uint8_t* g = glyphFor(*txt);
    for (int r = 0; r < 7; r++)
      for (int c = 0; c < 5; c++)
        if (g[r] & (1U << (4 - c))) fillRectBuf(x + c * scale, y + r * scale, scale, scale, fg);
    x += 6 * scale;
    txt++;
  }
}

static inline void tftCmd(uint8_t c)  { digitalWrite(TFT_DC, LOW);  SPI.transfer(c); }
static inline void tftData(uint8_t d) { digitalWrite(TFT_DC, HIGH); SPI.transfer(d); }

static void initST7789() {
  pinMode(TFT_BLK, OUTPUT);
  pinMode(TFT_RST, OUTPUT);
  pinMode(TFT_DC, OUTPUT);
  digitalWrite(TFT_BLK, LOW);

  SPI.begin(TFT_SCLK, -1, TFT_MOSI, TFT_CS);
  SPI.beginTransaction(SPISettings(TFT_SPI_HZ, MSBFIRST, TFT_SPI_MODE));

  digitalWrite(TFT_RST, HIGH); delay(10);
  digitalWrite(TFT_RST, LOW);  delay(20);
  digitalWrite(TFT_RST, HIGH); delay(120);

  tftCmd(0x01); delay(120);
  tftCmd(0x11); delay(120);
  tftCmd(0x3A); tftData(0x55);
  tftCmd(0x36); tftData(0x00);
  tftCmd(0x21);
  tftCmd(0x13);
  tftCmd(0x29); delay(20);

  memset(frameBuf, 0, sizeof(frameBuf));
  digitalWrite(TFT_BLK, HIGH);
}

static void pushFrameST7789() {
  const uint16_t x0 = TFT_X_OFFSET, x1 = TFT_X_OFFSET + SCREEN_W - 1;
  const uint16_t y0 = TFT_Y_OFFSET, y1 = TFT_Y_OFFSET + SCREEN_H - 1;
  tftCmd(0x2A); tftData(x0 >> 8); tftData(x0 & 0xFF); tftData(x1 >> 8); tftData(x1 & 0xFF);
  tftCmd(0x2B); tftData(y0 >> 8); tftData(y0 & 0xFF); tftData(y1 >> 8); tftData(y1 & 0xFF);
  tftCmd(0x2C);
  digitalWrite(TFT_DC, HIGH);
  SPI.writePixels((const uint8_t*)frameBuf, sizeof(frameBuf));
}

// ============================================================================
// 8. 3D POLYGON RENDERER
// ============================================================================
static Camera cam;
static const q16 CAM_Z = toQ16(5);
static const float CAM_ZF  = 5.0f;
static const float NEARZ   = 0.6f;
static const float FOCALF  = 120.0f;
static float camXf, camYf, camFxf, camFyf, camRxf, camRyf;
static float camBackF = 8.0f;

// adaptive crowd LOD (tuned every frame from the measured frame time)
static float pedRange = 40.0f;      // max draw distance for pedestrians
static float pedNear  = 16.0f;      // below this distance, full 6-box pedestrian

static const int DRAW_MAX = 160;
static DrawItem drawList[DRAW_MAX];
static int drawCount = 0;

static inline uint8_t fogFor(int32_t zUnits) {
  int32_t t = ((zUnits - 16) * 32) / 24;
  return (uint8_t)(t < 0 ? 0 : (t > 32 ? 32 : t));
}

static inline void colFill(int x, int y0, int y1, uint16_t c) {
  if (y0 < 0) y0 = 0;
  if (y1 >= SCREEN_H) y1 = SCREEN_H - 1;
  if (y1 < y0) return;
  uint16_t* p = &frameBuf[y0 * SCREEN_W + x];
  for (int y = y0; y <= y1; y++) { *p = c; p += SCREEN_W; }
}

static int16_t polyL[SCREEN_H], polyR[SCREEN_H];

static void fillPoly(const float* sx, const float* sy, int n, uint16_t color) {
  float minY = sy[0], maxY = sy[0];
  for (int i = 1; i < n; i++) {
    if (sy[i] < minY) minY = sy[i];
    if (sy[i] > maxY) maxY = sy[i];
  }
  if (maxY < 0.0f || minY >= (float)SCREEN_H) return;
  int y0 = (int)ceilf(minY); if (y0 < 0) y0 = 0;
  int y1 = (int)floorf(maxY); if (y1 > SCREEN_H - 1) y1 = SCREEN_H - 1;
  if (y0 > y1) return;
  for (int y = y0; y <= y1; y++) { polyL[y] = 32000; polyR[y] = -32000; }
  for (int i = 0; i < n; i++) {
    int j = (i + 1 == n) ? 0 : i + 1;
    float ax = sx[i], ay = sy[i], bx = sx[j], by = sy[j];
    if (ay == by) continue;
    if (ay > by) { float t = ax; ax = bx; bx = t; t = ay; ay = by; by = t; }
    int ys = (int)ceilf(ay); if (ys < y0) ys = y0;
    int ye = (int)floorf(by); if (ye > y1) ye = y1;
    if (ys > ye) continue;
    float slope = (bx - ax) / (by - ay);
    float x = ax + ((float)ys - ay) * slope;
    for (int y = ys; y <= ye; y++, x += slope) {
      float xc = x;
      if (xc < -2000.0f) xc = -2000.0f;
      if (xc >  2000.0f) xc =  2000.0f;
      int xl = (int)floorf(xc);
      int xr = (int)ceilf(xc);
      if (xl < polyL[y]) polyL[y] = (int16_t)xl;
      if (xr > polyR[y]) polyR[y] = (int16_t)xr;
    }
  }
  for (int y = y0; y <= y1; y++) {
    int xl = polyL[y], xr = polyR[y];
    if (xl > xr) continue;
    if (xl < 0) xl = 0;
    if (xr >= SCREEN_W) xr = SCREEN_W - 1;
    if (xl > xr) continue;
    uint16_t* d = &frameBuf[y * SCREEN_W + xl];
    for (int x = xl; x <= xr; x++) *d++ = color;
  }
}

static int clipNear(const CV* in, int n, CV* out) {
  int m = 0;
  for (int i = 0; i < n; i++) {
    const CV& a = in[i];
    const CV& b = in[(i + 1 == n) ? 0 : i + 1];
    bool ain = a.z >= NEARZ, bin = b.z >= NEARZ;
    if (ain) out[m++] = a;
    if (ain != bin) {
      float t = (NEARZ - a.z) / (b.z - a.z);
      CV c;
      c.x = a.x + (b.x - a.x) * t;
      c.z = NEARZ;
      c.h = a.h + (b.h - a.h) * t;
      out[m++] = c;
    }
  }
  return m;
}

static Frame makeFrame(float wx, float wy, ang16 hdg) {
  Frame f;
  float dx = wx - camXf, dy = wy - camYf;
  f.cx = dx * camRxf + dy * camRyf;
  f.cz = dx * camFxf + dy * camFyf;
  f.ch = (float)cosA(hdg) * INV65536;
  f.sh = (float)sinA(hdg) * INV65536;
  f.lx = f.ch * camRxf + f.sh * camRyf;
  f.lz = f.ch * camFxf + f.sh * camFyf;
  f.wx = -f.sh * camRxf + f.ch * camRyf;
  f.wz = -f.sh * camFxf + f.ch * camFyf;
  f.baseH = 0.0f;
  f.pitch = 0.0f;
  f.roll = 0.0f;
  f.fog = fogFor((int32_t)f.cz);
  return f;
}

static inline void P(float q[][3], int i, float l, float w, float z) {
  q[i][0] = l; q[i][1] = w; q[i][2] = z;
}

static void drawFace(const Frame& f, float p[][3], int n, float nl, float nw, float nz, uint16_t col) {
  CV a[10], b[12];
  for (int i = 0; i < n; i++) {
    float l = p[i][0], w = p[i][1];
    a[i].x = f.cx + l * f.lx + w * f.wx;
    a[i].z = f.cz + l * f.lz + w * f.wz;
    a[i].h = p[i][2] + f.baseH + l * f.pitch + w * f.roll;
  }
  float nxc = nl * f.lx + nw * f.wx;
  float nzc = nl * f.lz + nw * f.wz;
  if (nxc * a[0].x + nzc * a[0].z + nz * (a[0].h - CAM_ZF) >= 0.0f) return;

  float nlen = sqrtf(nl * nl + nw * nw + nz * nz);
  if (nlen < 1e-4f) return;
  float inv = 1.0f / nlen;
  float nWx = (nl * f.ch - nw * f.sh) * inv;
  float nWy = (nl * f.sh + nw * f.ch) * inv;
  float nWz = nz * inv;
  float dp = nWx * 0.55f + nWy * 0.35f + nWz * 0.76f;
  if (dp < 0.0f) dp = 0.0f;
  uint16_t c = scale565(col, (uint8_t)(14 + (int)(18.0f * dp)));
  if (f.fog) c = mix565(c, COL_HAZE, f.fog);

  int m = clipNear(a, n, b);
  if (m < 3) return;
  float sx[12], sy[12];
  for (int i = 0; i < m; i++) {
    float iz = 1.0f / b[i].z;
    sx[i] = 120.0f + b[i].x * FOCALF * iz;
    sy[i] = 120.0f + (CAM_ZF - b[i].h) * FOCALF * iz;
  }
  fillPoly(sx, sy, m, c);
}

static void drawBoxF(const Frame& f, float l0, float l1, float w0, float w1, float z0, float z1, uint16_t col) {
  float q[4][3];
  P(q,0,l0,w0,z1); P(q,1,l1,w0,z1); P(q,2,l1,w1,z1); P(q,3,l0,w1,z1);
  drawFace(f, q, 4, 0, 0, 1, col);
  P(q,0,l1,w0,z0); P(q,1,l1,w1,z0); P(q,2,l1,w1,z1); P(q,3,l1,w0,z1);
  drawFace(f, q, 4, 1, 0, 0, col);
  P(q,0,l0,w0,z0); P(q,1,l0,w1,z0); P(q,2,l0,w1,z1); P(q,3,l0,w0,z1);
  drawFace(f, q, 4, -1, 0, 0, col);
  P(q,0,l0,w1,z0); P(q,1,l1,w1,z0); P(q,2,l1,w1,z1); P(q,3,l0,w1,z1);
  drawFace(f, q, 4, 0, 1, 0, col);
  P(q,0,l0,w0,z0); P(q,1,l1,w0,z0); P(q,2,l1,w0,z1); P(q,3,l0,w0,z1);
  drawFace(f, q, 4, 0, -1, 0, col);
}

// One quad of an 8-vertex hull
static void quadV(const Frame& f, float v[][3], int a, int b, int c, int d,
                  float nl, float nw, float nz, uint16_t col) {
  float q[4][3];
  for (int k = 0; k < 3; k++) { q[0][k] = v[a][k]; q[1][k] = v[b][k]; q[2][k] = v[c][k]; q[3][k] = v[d][k]; }
  drawFace(f, q, 4, nl, nw, nz, col);
}

// Deformable box. fL/fR crush the +l end (front) corners, rL/rR crush the -l end (rear)
// corners: each corner vertex is pulled inward, the top ones further than the bottom ones
// (that is the "dent": the mesh vertices at the impact corner are physically displaced).
static void drawHull(const Frame& f, float l0, float l1, float w, float z0, float z1,
                     float fL, float fR, float rL, float rR, uint16_t side, uint16_t top) {
  float v[8][3];
  P(v,0, l0 + rL * 0.6f, -w, z0);          P(v,1, l1 - fL * 0.6f, -w, z0);
  P(v,2, l1 - fR * 0.6f,  w, z0);          P(v,3, l0 + rR * 0.6f,  w, z0);
  P(v,4, l0 + rL, -w + rL * 0.15f, z1);    P(v,5, l1 - fL, -w + fL * 0.15f, z1);
  P(v,6, l1 - fR,  w - fR * 0.15f, z1);    P(v,7, l0 + rR,  w - rR * 0.15f, z1);
  quadV(f, v, 4, 5, 6, 7,  0,  0, 1, top);
  quadV(f, v, 1, 2, 6, 5,  1,  0, 0, side);
  quadV(f, v, 0, 3, 7, 4, -1,  0, 0, side);
  quadV(f, v, 3, 2, 6, 7,  0,  1, 0, side);
  quadV(f, v, 0, 1, 5, 4,  0, -1, 0, side);
}

static void drawWindowed(const Frame& f, float q[][3], float nl, float nw, float nz,
                         uint16_t bodyC, uint16_t glassC, float k, bool detail) {
  if (!detail) { drawFace(f, q, 4, nl, nw, nz, glassC); return; }
  drawFace(f, q, 4, nl, nw, nz, bodyC);
  float c0 = 0, c1 = 0, c2 = 0;
  for (int i = 0; i < 4; i++) { c0 += q[i][0]; c1 += q[i][1]; c2 += q[i][2]; }
  c0 *= 0.25f; c1 *= 0.25f; c2 *= 0.25f;
  float g[4][3];
  for (int i = 0; i < 4; i++) {
    g[i][0] = c0 + (q[i][0] - c0) * k;
    g[i][1] = c1 + (q[i][1] - c1) * k;
    g[i][2] = c2 + (q[i][2] - c2) * k;
  }
  drawFace(f, g, 4, nl, nw, nz, glassC);
}

static inline void camXZ(float wx, float wy, float& x, float& z) {
  float dx = wx - camXf, dy = wy - camYf;
  x = dx * camRxf + dy * camRyf;
  z = dx * camFxf + dy * camFyf;
}

static void drawWall(float ax, float az, float bx, float bz, float L, float H,
                     uint16_t wallC, uint16_t trimC, uint16_t glassC, uint16_t litC, uint16_t shopC,
                     uint32_t seed) {
  float au = 0.0f, bu = L;
  if (az < NEARZ && bz < NEARZ) return;
  if (az < NEARZ) {
    float t = (NEARZ - az) / (bz - az);
    ax += (bx - ax) * t; au += (bu - au) * t; az = NEARZ;
  } else if (bz < NEARZ) {
    float t = (NEARZ - bz) / (az - bz);
    bx += (ax - bx) * t; bu += (au - bu) * t; bz = NEARZ;
  }
  float iz0 = 1.0f / az, iz1 = 1.0f / bz;
  float sx0 = 120.0f + ax * FOCALF * iz0, sx1 = 120.0f + bx * FOCALF * iz1;
  if (sx0 > sx1) {
    float t = sx0; sx0 = sx1; sx1 = t;
    t = iz0; iz0 = iz1; iz1 = t;
    t = au; au = bu; bu = t;
  }
  if (sx1 < 0.0f || sx0 >= (float)SCREEN_W || sx1 - sx0 < 0.5f) return;
  int xs = (int)ceilf(sx0 - 0.5f); if (xs < 0) xs = 0;
  int xe = (int)floorf(sx1 - 0.5f); if (xe >= SCREEN_W) xe = SCREEN_W - 1;
  if (xs > xe) return;

  float invSpan = 1.0f / (sx1 - sx0);
  float uz0 = au * iz0, uz1 = bu * iz1;
  float gb0 = 120.0f + CAM_ZF * FOCALF * iz0, gb1 = 120.0f + CAM_ZF * FOCALF * iz1;
  float gt0 = 120.0f + (CAM_ZF - H) * FOCALF * iz0, gt1 = 120.0f + (CAM_ZF - H) * FOCALF * iz1;
  int nF = (int)((H - 0.6f) / 3.0f);

  for (int x = xs; x <= xe; x++) {
    float s = ((float)x + 0.5f - sx0) * invSpan;
    float izc = iz0 + (iz1 - iz0) * s;
    float zc = 1.0f / izc;
    float yb = gb0 + (gb1 - gb0) * s;
    float yt = gt0 + (gt1 - gt0) * s;
    int iyb = (int)yb, iyt = (int)yt;
    if (iyb < 0 || iyt >= SCREEN_H) continue;
    colFill(x, iyt, iyb, wallC);
    float ycor = 120.0f + (CAM_ZF - (H - 0.7f)) * FOCALF * izc;
    colFill(x, iyt, (int)ycor, trimC);
    if (zc > 40.0f) continue;

    float u = (uz0 + (uz1 - uz0) * s) * zc;
    float q = u * 0.5f;
    float fr = q - floorf(q);
    if (fr < 0.2f || fr > 0.8f) continue;
    int wi = (int)floorf(q);
    int j0 = (int)floorf((CAM_ZF - zc) / 3.0f); if (j0 < 0) j0 = 0;
    int j1 = (int)floorf((CAM_ZF + zc) / 3.0f); if (j1 > nF - 1) j1 = nF - 1;
    for (int j = j0; j <= j1; j++) {
      float h0 = (j == 0) ? 0.3f : (j * 3.0f + 0.7f);
      float h1 = (j == 0) ? 2.3f : (j * 3.0f + 2.3f);
      int ya = (int)(120.0f + (CAM_ZF - h1) * FOCALF * izc);
      int yd = (int)(120.0f + (CAM_ZF - h0) * FOCALF * izc);
      uint32_t hh = seed + (uint32_t)(wi + 64) * 40503u + (uint32_t)j * 9973u;
      hh ^= hh >> 15; hh *= 2246822519u; hh ^= hh >> 13;
      uint16_t col = (j == 0) ? shopC : (((hh & 7u) == 0u) ? litC : glassC);
      colFill(x, ya, yd, col);
    }
  }
}

static const BldgPal PAL_PORT[4] = {
  {rgb565(150, 98, 78),  rgb565(110, 104, 98),  rgb565(52, 58, 68)},
  {rgb565(128, 128, 124), rgb565(95, 95, 92),   rgb565(48, 56, 66)},
  {rgb565(112, 100, 92), rgb565(80, 72, 66),    rgb565(40, 46, 54)},
  {rgb565(172, 150, 120), rgb565(120, 104, 84), rgb565(56, 62, 70)}
};
static const BldgPal PAL_STAUN[4] = {
  {rgb565(120, 130, 146), rgb565(88, 96, 110),  rgb565(36, 66, 100)},
  {rgb565(152, 156, 162), rgb565(110, 114, 122), rgb565(44, 72, 104)},
  {rgb565(92, 108, 130), rgb565(70, 82, 100),   rgb565(30, 58, 92)},
  {rgb565(172, 166, 150), rgb565(128, 122, 108), rgb565(52, 70, 92)}
};
static const BldgPal PAL_SHORE[4] = {
  {rgb565(204, 188, 160), rgb565(160, 140, 112), rgb565(60, 74, 90)},
  {rgb565(168, 122, 102), rgb565(124, 88, 72),   rgb565(52, 62, 76)},
  {rgb565(152, 172, 152), rgb565(112, 130, 112), rgb565(52, 70, 80)},
  {rgb565(190, 190, 202), rgb565(140, 140, 152), rgb565(54, 66, 90)}
};

static void drawBuilding(int bx, int by, int h) {
  float x0 = (float)(bx * 16 + 4), x1 = x0 + 8.0f;
  float y0 = (float)(by * 16 + 4), y1 = y0 + 8.0f;
  uint32_t hv = blockHash(bx, by);
  uint8_t dist = districtAtGrid(bx * 4 + 1);
  const BldgPal* tab = (dist == 0) ? PAL_PORT : ((dist == 1) ? PAL_STAUN : PAL_SHORE);
  const BldgPal& pal = tab[(hv >> 20) & 3];

  float nx = camXf < x0 ? x0 : (camXf > x1 ? x1 : camXf);
  float ny = camYf < y0 ? y0 : (camYf > y1 ? y1 : camYf);
  float dd = sqrtf((camXf - nx) * (camXf - nx) + (camYf - ny) * (camYf - ny));
  uint8_t fg = fogFor((int32_t)(dd * 0.75f));

  uint16_t wallX = fogC(scale565(pal.wall, 23), fg), wallY = fogC(pal.wall, fg);
  uint16_t trimX = fogC(scale565(pal.trim, 23), fg), trimY = fogC(pal.trim, fg);
  uint16_t glass = fogC(pal.win, fg);
  uint16_t lit   = fogC(rgb565(238, 214, 120), fg);
  uint16_t shop  = fogC(rgb565(190, 160, 96), fg);

  float ax, az, bxx, bz;
  float Hf = (float)h;
  if (camXf < x0) { camXZ(x0, y0, ax, az); camXZ(x0, y1, bxx, bz); drawWall(ax, az, bxx, bz, 8.0f, Hf, wallX, trimX, glass, lit, shop, hv + 1u); }
  if (camXf > x1) { camXZ(x1, y0, ax, az); camXZ(x1, y1, bxx, bz); drawWall(ax, az, bxx, bz, 8.0f, Hf, wallX, trimX, glass, lit, shop, hv + 2u); }
  if (camYf < y0) { camXZ(x0, y0, ax, az); camXZ(x1, y0, bxx, bz); drawWall(ax, az, bxx, bz, 8.0f, Hf, wallY, trimY, glass, lit, shop, hv + 3u); }
  if (camYf > y1) { camXZ(x0, y1, ax, az); camXZ(x1, y1, bxx, bz); drawWall(ax, az, bxx, bz, 8.0f, Hf, wallY, trimY, glass, lit, shop, hv + 4u); }
}

// ============================================================================
// 9. VEHICLES, PEOPLE, PEDESTRIANS, EFFECTS (all polygon / sprite based)
// ============================================================================
static const float OCT_C[8] = { 0.924f,  0.383f, -0.383f, -0.924f, -0.924f, -0.383f,  0.383f,  0.924f};
static const float OCT_S[8] = { 0.383f,  0.924f,  0.924f,  0.383f, -0.383f, -0.924f, -0.924f, -0.383f};

static void drawOct(const Frame& f, float cl, float wp, float cz, float r, float side, uint16_t col) {
  float q[8][3];
  for (int k = 0; k < 8; k++) { q[k][0] = cl + r * OCT_C[k]; q[k][1] = wp; q[k][2] = cz + r * OCT_S[k]; }
  drawFace(f, q, 8, 0.0f, side, 0.0f, col);
}

static void drawCar(int idx, uint32_t nowMs) {
  const WorldCar& c = worldCars[idx];
  const VehicleSpec& spec = VEHICLE_ROSTER[c.model];
  const CarStyle s = styleFor(c.model);
  Frame f = makeFrame(fq(c.x), fq(c.y), c.heading);
  if (f.cz < -3.5f || f.cz > 62.0f) return;
  const bool detail = f.cz < 32.0f;
  const bool burnt = c.wrecked;

  const uint16_t body    = burnt ? COL_CHAR : spec.color;
  const uint16_t trim    = burnt ? COL_CHAR2 : rgb565(176, 32, 40);          // Stinger red
  const uint16_t glass   = burnt ? rgb565(8, 8, 10) : rgb565(26, 40, 60);
  const uint16_t glassHi = burnt ? rgb565(14, 14, 16) : rgb565(70, 98, 128);
  const uint16_t tire    = rgb565(22, 22, 25);
  const uint16_t hub     = burnt ? rgb565(50, 50, 52) : rgb565(165, 168, 176);
  const uint16_t arch    = rgb565(6, 6, 8);
  const uint16_t bump    = burnt ? COL_CHAR2 : ((s.flags & CF_REDTRIM) ? trim : rgb565(72, 74, 80));
  const uint16_t engineC = burnt ? rgb565(10, 10, 12) : rgb565(36, 36, 40);
  const uint16_t lampC   = burnt ? rgb565(18, 18, 18) : rgb565(255, 246, 200);
  const uint16_t tailC   = burnt ? rgb565(18, 14, 14) : rgb565(210, 24, 24);
  const float hl = s.hl, hw = s.hw;
  const float dFL = c.dent[0], dFR = c.dent[1], dRL = c.dent[2], dRR = c.dent[3];
  float q[4][3];

  // ground shadow stays on the ground even when the wreck is airborne
  if (detail) {
    Frame sf = f; sf.baseH = 0.0f; sf.pitch = 0.0f; sf.roll = 0.0f;
    P(q,0,-hl-0.25f,-hw-0.2f,0.03f); P(q,1,hl+0.25f,-hw-0.2f,0.03f);
    P(q,2,hl+0.25f,hw+0.2f,0.03f);   P(q,3,-hl-0.25f,hw+0.2f,0.03f);
    drawFace(sf, q, 4, 0, 0, 1, rgb565(20, 20, 24));
  }
  f.baseH = c.lift; f.pitch = c.pitch; f.roll = c.roll;

  // lower body (deformable hull; split into hood / mid / boot when a panel is missing)
  const float zLo = s.zLow + 0.12f, zb = s.zBelt;
  drawBoxF(f, -hl + 0.1f, hl - 0.1f, -hw + 0.02f, hw - 0.02f, s.zLow, s.zLow + 0.16f, arch);
  bool hoodOff = (c.partsOff & 4) && styleHasHood(s);
  bool bootOff = (c.partsOff & 8) && styleHasBoot(s);
  if (!hoodOff && !bootOff) {
    drawHull(f, -hl, hl, hw, zLo, zb, dFL, dFR, dRL, dRR, body, body);
  } else {
    float zF = hoodOff ? zb - 0.28f : zb;
    float zR = bootOff ? zb - 0.22f : zb;
    bool frontFirst = f.lz > 0.0f;                 // draw the far end first
    for (int pass = 0; pass < 3; pass++) {
      int sec = frontFirst ? pass : 2 - pass;
      if (sec == 0)      drawHull(f, s.cabFB, hl, hw, zLo, zF, dFL, dFR, 0, 0, body, hoodOff ? engineC : body);
      else if (sec == 1) drawHull(f, s.cabRB, s.cabFB, hw, zLo, zb, 0, 0, 0, 0, body, body);
      else               drawHull(f, -hl, s.cabRB, hw, zLo, zR, 0, 0, dRL, dRR, body, bootOff ? engineC : body);
    }
  }

  if (detail) {
    if ((s.flags & CF_WHITEDOOR) && !burnt) {
      drawBoxF(f, -0.9f, 0.9f, hw, hw + 0.012f, s.zLow + 0.15f, s.zBelt - 0.02f, COL_WHITE);
      drawBoxF(f, -0.9f, 0.9f, -hw - 0.012f, -hw, s.zLow + 0.15f, s.zBelt - 0.02f, COL_WHITE);
    }
    if ((s.flags & CF_STRIPE) && !burnt) {
      drawBoxF(f, -hl * 0.85f, hl * 0.85f, hw, hw + 0.012f, s.zLow + 0.35f, s.zLow + 0.6f, COL_RED);
      drawBoxF(f, -hl * 0.85f, hl * 0.85f, -hw - 0.012f, -hw, s.zLow + 0.35f, s.zLow + 0.6f, COL_RED);
    }
    if (s.flags & CF_REDTRIM) {      // Stinger: red rear-quarter swoosh
      drawBoxF(f, -hl * 0.92f, -0.35f, hw, hw + 0.012f, s.zLow + 0.28f, zb - 0.08f, trim);
      drawBoxF(f, -hl * 0.92f, -0.35f, -hw - 0.012f, -hw, s.zLow + 0.28f, zb - 0.08f, trim);
    }
    // bumpers (follow the dent, vanish when detached)
    float dF = (dFL + dFR) * 0.5f, dR = (dRL + dRR) * 0.5f;
    if (!(c.partsOff & 1)) drawBoxF(f, hl - 0.05f - dF, hl + 0.12f - dF, -hw + 0.04f, hw - 0.04f, s.zLow + 0.02f, s.zLow + 0.3f, bump);
    if (!(c.partsOff & 2)) drawBoxF(f, -hl - 0.12f + dR, -hl + 0.05f + dR, -hw + 0.04f, hw - 0.04f, s.zLow + 0.02f, s.zLow + 0.3f, bump);

    // lamps, grille, plate (pushed back with the dent, broken when crushed)
    float lz0 = zb - 0.34f, lz1 = zb - 0.14f;
    if (dFL < 0.35f) {
      float lx = hl + 0.012f - dFL * 0.75f;
      P(q,0,lx,-hw+0.12f,lz0); P(q,1,lx,-hw+0.45f,lz0); P(q,2,lx,-hw+0.45f,lz1); P(q,3,lx,-hw+0.12f,lz1);
      drawFace(f, q, 4, 1, 0, 0, lampC);
    }
    if (dFR < 0.35f) {
      float lx = hl + 0.012f - dFR * 0.75f;
      P(q,0,lx,hw-0.45f,lz0); P(q,1,lx,hw-0.12f,lz0); P(q,2,lx,hw-0.12f,lz1); P(q,3,lx,hw-0.45f,lz1);
      drawFace(f, q, 4, 1, 0, 0, lampC);
    }
    if (dF < 0.35f) {
      float lx = hl + 0.012f - dF * 0.75f;
      P(q,0,lx,-0.4f,lz0); P(q,1,lx,0.4f,lz0); P(q,2,lx,0.4f,lz1); P(q,3,lx,-0.4f,lz1);
      drawFace(f, q, 4, 1, 0, 0, rgb565(34, 34, 38));
    }
    if (dRL < 0.35f) {
      float lx = -hl - 0.012f + dRL * 0.75f;
      P(q,0,lx,-hw+0.1f,lz0); P(q,1,lx,-hw+0.5f,lz0); P(q,2,lx,-hw+0.5f,lz1); P(q,3,lx,-hw+0.1f,lz1);
      drawFace(f, q, 4, -1, 0, 0, tailC);
    }
    if (dRR < 0.35f) {
      float lx = -hl - 0.012f + dRR * 0.75f;
      P(q,0,lx,hw-0.5f,lz0); P(q,1,lx,hw-0.1f,lz0); P(q,2,lx,hw-0.1f,lz1); P(q,3,lx,hw-0.5f,lz1);
      drawFace(f, q, 4, -1, 0, 0, tailC);
    }
    if (dR < 0.35f && !burnt) {
      float lx = -hl - 0.013f + dR * 0.75f;
      P(q,0,lx,-0.3f,lz0); P(q,1,lx,0.3f,lz0); P(q,2,lx,0.3f,lz1-0.04f); P(q,3,lx,-0.3f,lz1-0.04f);
      drawFace(f, q, 4, -1, 0, 0, rgb565(230, 230, 220));
    }

    // wheels
    for (int side = -1; side <= 1; side += 2) {
      float wp = (float)side * (hw + 0.015f);
      for (int end = -1; end <= 1; end += 2) {
        float cl = (float)end * s.wheelL;
        drawOct(f, cl, wp, s.wheelR, s.wheelR + 0.1f, (float)side, arch);
        drawOct(f, cl, wp + 0.004f * side, s.wheelR, s.wheelR, (float)side, tire);
        drawOct(f, cl, wp + 0.008f * side, s.wheelR, s.wheelR * 0.55f, (float)side, hub);
      }
    }

    // spoiler (Stinger): red wing plate on two posts
    if (s.flags & CF_SPOILER) {
      drawBoxF(f, -hl + 0.15f, -hl + 0.3f, -hw + 0.3f, -hw + 0.4f, zb, zb + 0.24f, arch);
      drawBoxF(f, -hl + 0.15f, -hl + 0.3f,  hw - 0.4f,  hw - 0.3f, zb, zb + 0.24f, arch);
      drawBoxF(f, -hl - 0.1f, -hl + 0.55f, -hw + 0.05f, hw - 0.05f, zb + 0.22f, zb + 0.3f, trim);
    }
  }

  // cabin (tapered hull)
  const float wb = hw - 0.06f, wt = hw - s.taper;
  const float zt = s.zRoof, dz = zt - zb;

  P(q,0,s.cabFB,-wb,zb); P(q,1,s.cabFB,wb,zb); P(q,2,s.cabFT,wt,zt); P(q,3,s.cabFT,-wt,zt);
  drawWindowed(f, q, dz, 0.0f, -(s.cabFT - s.cabFB), body, glassHi, 0.86f, detail);

  P(q,0,s.cabRB,-wb,zb); P(q,1,s.cabRB,wb,zb); P(q,2,s.cabRT,wt,zt); P(q,3,s.cabRT,-wt,zt);
  if (s.flags & CF_NOREARGLASS) drawFace(f, q, 4, -dz, 0.0f, (s.cabRT - s.cabRB), body);
  else                          drawWindowed(f, q, -dz, 0.0f, (s.cabRT - s.cabRB), body, glass, 0.86f, detail);

  int nP = (int)((s.cabFB - s.cabRB) / 1.8f);
  for (int side = -1; side <= 1; side += 2) {
    float sd = (float)side;
    P(q,0,s.cabFB,sd*wb,zb); P(q,1,s.cabRB,sd*wb,zb); P(q,2,s.cabRT,sd*wt,zt); P(q,3,s.cabFT,sd*wt,zt);
    drawWindowed(f, q, 0.0f, sd * dz, wb - wt, body, glass, 0.84f, detail);
    if (detail) {
      for (int p = 1; p <= nP; p++) {
        float t = (float)p / (float)(nP + 1);
        float lb = s.cabFB + (s.cabRB - s.cabFB) * t;
        float lt = s.cabFT + (s.cabRT - s.cabFT) * t;
        P(q,0,lb-0.07f,sd*wb,zb); P(q,1,lb+0.07f,sd*wb,zb); P(q,2,lt+0.07f,sd*wt,zt); P(q,3,lt-0.07f,sd*wt,zt);
        drawFace(f, q, 4, 0.0f, sd * dz, wb - wt, body);
      }
    }
  }

  P(q,0,s.cabFT,-wt,zt); P(q,1,s.cabFT,wt,zt); P(q,2,s.cabRT,wt,zt); P(q,3,s.cabRT,-wt,zt);
  drawFace(f, q, 4, 0, 0, 1, body);

  if (detail && !burnt) {
    if (s.flags & CF_TAXI)    // amber roof sign like the GTA III cab
      drawBoxF(f, -0.25f, 0.15f, -0.35f, 0.35f, zt, zt + 0.24f, rgb565(255, 214, 90));
    if (s.flags & CF_LIGHTBAR) {
      bool ph = ((nowMs / 180UL) & 1UL) != 0;
      uint16_t red = rgb565(235, 30, 30), blue = rgb565(40, 80, 245);
      float lc = (s.cabFT + s.cabRT) * 0.5f;
      drawBoxF(f, lc - 0.18f, lc + 0.18f, -0.75f, -0.04f, zt, zt + 0.15f, ph ? red : blue);
      drawBoxF(f, lc - 0.18f, lc + 0.18f, 0.04f, 0.75f,  zt, zt + 0.15f, ph ? blue : red);
    }
  }
}

static void drawWeaponModel(const Frame& f, WeaponId w, float ol, float ow, float oz, float s, bool swingBat) {
  const uint16_t steel = rgb565(88, 92, 100), dark = rgb565(30, 32, 36);
  const uint16_t grip = rgb565(60, 38, 24), wood = rgb565(176, 120, 58), tape = rgb565(34, 34, 38);
  if (w == WPN_PISTOL) {
    drawBoxF(f, ol, ol + 0.5f * s, ow - 0.045f * s, ow + 0.045f * s, oz, oz + 0.12f * s, steel);
    drawBoxF(f, ol + 0.5f * s, ol + 0.58f * s, ow - 0.03f * s, ow + 0.03f * s, oz + 0.03f * s, oz + 0.09f * s, dark);
    drawBoxF(f, ol, ol + 0.15f * s, ow - 0.04f * s, ow + 0.04f * s, oz - 0.22f * s, oz, grip);
  } else if (w == WPN_SMG) {
    drawBoxF(f, ol - 0.1f * s, ol + 0.65f * s, ow - 0.05f * s, ow + 0.05f * s, oz - 0.02f * s, oz + 0.16f * s, dark);
    drawBoxF(f, ol + 0.65f * s, ol + 1.0f * s, ow - 0.025f * s, ow + 0.025f * s, oz + 0.05f * s, oz + 0.1f * s, steel);
    drawBoxF(f, ol + 0.12f * s, ol + 0.24f * s, ow - 0.03f * s, ow + 0.03f * s, oz - 0.32f * s, oz - 0.02f * s, steel);
    drawBoxF(f, ol - 0.42f * s, ol - 0.1f * s, ow - 0.03f * s, ow + 0.03f * s, oz + 0.02f * s, oz + 0.12f * s, grip);
    drawBoxF(f, ol + 0.2f * s, ol + 0.3f * s, ow - 0.02f * s, ow + 0.02f * s, oz + 0.16f * s, oz + 0.22f * s, steel);
  } else if (w == WPN_BAT) {
    if (swingBat) {
      drawBoxF(f, ol, ol + 0.5f * s, ow - 0.05f * s, ow + 0.05f * s, oz - 0.04f * s, oz + 0.06f * s, tape);
      drawBoxF(f, ol + 0.5f * s, ol + 1.4f * s, ow - 0.09f * s, ow + 0.09f * s, oz - 0.07f * s, oz + 0.11f * s, wood);
    } else {
      drawBoxF(f, ol - 0.05f * s, ol + 0.05f * s, ow - 0.05f * s, ow + 0.05f * s, oz - 0.15f * s, oz + 0.5f * s, tape);
      drawBoxF(f, ol - 0.08f * s, ol + 0.08f * s, ow - 0.08f * s, ow + 0.08f * s, oz + 0.5f * s, oz + 1.2f * s, wood);
    }
  }
}

// Claude-style protagonist: black jacket, olive cargo pants, white sneakers, dark hair
static void drawPerson(float x, float y, ang16 hdg, uint16_t jacket, uint16_t pants, uint16_t skin,
                       bool moving, bool flail, bool armed, WeaponId wpn, uint32_t nowMs) {
  Frame f = makeFrame(x, y, hdg);
  if (f.cz < -2.0f || f.cz > 60.0f) return;
  float ph = (float)nowMs * 0.012f;
  float sw = moving ? sinf(ph) * 0.35f : 0.0f;
  if (flail) f.baseH = sinf(ph * 2.0f) * 0.08f;
  const uint16_t shoe = rgb565(226, 226, 230);
  const bool nearP = f.cz < 22.0f;

  bool gun = armed && (wpn == WPN_PISTOL || wpn == WPN_SMG);
  uint32_t swingAge = nowMs - player.swingStartMs;
  bool swinging = armed && player.swingStartMs != 0 && swingAge < 220UL;
  float swingT = swinging ? (float)swingAge / 220.0f : 0.0f;

  // legs + sneakers
  drawBoxF(f, sw - 0.12f, sw + 0.12f, -0.30f, -0.04f, 0.12f, 0.95f, pants);
  drawBoxF(f, -sw - 0.12f, -sw + 0.12f, 0.04f, 0.30f, 0.12f, 0.95f, pants);
  if (nearP) {
    drawBoxF(f, sw - 0.14f, sw + 0.22f, -0.31f, -0.03f, 0.0f, 0.12f, shoe);
    drawBoxF(f, -sw - 0.14f, -sw + 0.22f, 0.03f, 0.31f, 0.0f, 0.12f, shoe);
  }
  // torso (jacket slightly longer than the hips)
  drawBoxF(f, -0.17f, 0.17f, -0.34f, 0.34f, 0.88f, 1.70f, jacket);
  // left arm
  if (flail) drawBoxF(f, -0.09f, 0.09f, -0.50f, -0.36f, 1.5f + 0.2f * sinf(ph * 3.0f), 2.35f, jacket);
  else       drawBoxF(f, -sw - 0.09f, -sw + 0.09f, -0.46f, -0.34f, 0.95f, 1.65f, jacket);
  // right arm
  float handL = 0.1f, handZ = 0.95f;
  if (flail) {
    drawBoxF(f, -0.09f, 0.09f, 0.36f, 0.50f, 1.5f + 0.2f * sinf(ph * 3.0f + 2.0f), 2.35f, jacket);
  } else if (gun) {
    drawBoxF(f, 0.0f, 0.6f, 0.34f, 0.46f, 1.3f, 1.46f, jacket);
    drawBoxF(f, 0.55f, 0.72f, 0.33f, 0.47f, 1.28f, 1.48f, skin);
    handL = 0.55f; handZ = 1.3f;
  } else if (swinging) {
    float ext = sinf(swingT * 3.14159f) * 0.75f;
    drawBoxF(f, 0.0f, 0.15f + ext, 0.34f, 0.46f, 1.25f, 1.45f, jacket);
    drawBoxF(f, ext + 0.05f, ext + 0.28f, 0.33f, 0.47f, 1.22f, 1.46f, skin);
    handL = ext + 0.1f; handZ = 1.3f;
  } else {
    drawBoxF(f, sw - 0.09f, sw + 0.09f, 0.34f, 0.46f, 0.95f, 1.65f, jacket);
    handL = sw; handZ = 0.95f;
  }
  // head + short dark hair
  drawBoxF(f, -0.17f, 0.17f, -0.17f, 0.17f, 1.70f, 2.05f, skin);
  drawBoxF(f, -0.18f, 0.18f, -0.18f, 0.18f, 1.97f, 2.1f, rgb565(28, 20, 16));
  if (armed && wpn != WPN_FISTS) {
    if (gun) {
      drawWeaponModel(f, wpn, handL - 0.05f, 0.4f, handZ - 0.02f, 1.0f, false);
      if (nowMs < player.flashUntilMs) {
        float tip = handL - 0.05f + (wpn == WPN_SMG ? 1.0f : 0.58f);
        drawBoxF(f, tip, tip + 0.4f, 0.3f, 0.5f, handZ, handZ + 0.16f, rgb565(255, 228, 90));
        drawBoxF(f, tip, tip + 0.22f, 0.36f, 0.44f, handZ + 0.03f, handZ + 0.12f, COL_WHITE);
      }
    } else if (wpn == WPN_BAT) {
      if (swinging) drawWeaponModel(f, wpn, handL - 0.05f, 0.4f, handZ, 1.0f, true);
      else          drawWeaponModel(f, wpn, 0.12f, 0.45f, 0.9f, 1.0f, false);
    }
  }
}

// ---- pedestrians: pooled, two LODs (6 boxes near, 3 boxes far) ----
static void drawPedAlive(const Ped& p, uint32_t nowMs) {
  Frame f = makeFrame(fq(p.x), fq(p.y), p.hdg);
  if (f.cz < -2.0f || f.cz > pedRange) return;
  uint16_t jacket = PED_JACKET[p.pal & 7];
  uint16_t pants  = PED_PANTS[(p.pal >> 3) & 3];
  uint16_t skin   = PED_SKIN[(p.pal >> 5) & 3];
  if (f.cz < pedNear) {
    float sw = fq(sinA((ang16)(nowMs * 11UL + (uint32_t)p.pal * 977UL))) * 0.3f;
    drawBoxF(f, sw - 0.12f, sw + 0.12f, -0.30f, -0.04f, 0.0f, 0.95f, pants);
    drawBoxF(f, -sw - 0.12f, -sw + 0.12f, 0.04f, 0.30f, 0.0f, 0.95f, pants);
    drawBoxF(f, -0.17f, 0.17f, -0.34f, 0.34f, 0.95f, 1.70f, jacket);
    drawBoxF(f, -sw - 0.09f, -sw + 0.09f, -0.46f, -0.34f, 0.95f, 1.65f, jacket);
    drawBoxF(f, sw - 0.09f, sw + 0.09f, 0.34f, 0.46f, 0.95f, 1.65f, jacket);
    drawBoxF(f, -0.17f, 0.17f, -0.17f, 0.17f, 1.70f, 2.05f, skin);
  } else {
    drawBoxF(f, -0.14f, 0.14f, -0.30f, 0.30f, 0.0f, 0.95f, pants);
    drawBoxF(f, -0.17f, 0.17f, -0.40f, 0.40f, 0.95f, 1.70f, jacket);
    drawBoxF(f, -0.17f, 0.17f, -0.17f, 0.17f, 1.70f, 2.05f, skin);
  }
}

static const float BLOOD_IRR[8] = {1.0f, 0.8f, 1.1f, 0.85f, 1.05f, 0.8f, 1.0f, 0.9f};

// Fallen ragdoll (drops to the ground in ~220 ms) with a growing flat blood pool beneath it
static void drawDeadPed(const Ped& p, uint32_t nowMs) {
  Frame f = makeFrame(fq(p.x), fq(p.y), p.hdg);
  if (f.cz < -2.0f || f.cz > 60.0f) return;
  uint32_t age = nowMs - p.deadMs;
  float grow = age > 2500UL ? 1.0f : (float)age / 2500.0f;
  float rad = 0.25f + 0.9f * grow;

  float q[8][3];
  for (int k = 0; k < 8; k++) {
    q[k][0] = rad * OCT_C[k] * BLOOD_IRR[k];
    q[k][1] = rad * OCT_S[k] * BLOOD_IRR[k];
    q[k][2] = 0.02f;
  }
  drawFace(f, q, 8, 0.0f, 0.0f, 1.0f, rgb565(120, 6, 10));
  for (int k = 0; k < 8; k++) { q[k][0] *= 0.5f; q[k][1] *= 0.5f; q[k][2] = 0.03f; }
  drawFace(f, q, 8, 0.0f, 0.0f, 1.0f, rgb565(165, 12, 16));

  uint16_t jacket = PED_JACKET[p.pal & 7];
  uint16_t pants  = PED_PANTS[(p.pal >> 3) & 3];
  uint16_t skin   = PED_SKIN[(p.pal >> 5) & 3];
  f.baseH = age < 220UL ? 0.55f * (1.0f - (float)age / 220.0f) : 0.0f;
  float sp = (float)(p.pal & 3) * 0.08f;
  drawBoxF(f, -1.00f, -0.25f, -0.32f, -0.08f - sp, 0.0f, 0.20f, pants);
  drawBoxF(f, -0.95f - sp, -0.25f, 0.08f + sp, 0.30f, 0.0f, 0.20f, pants);
  drawBoxF(f, -0.25f, 0.45f, -0.30f, 0.30f, 0.0f, 0.28f, jacket);
  drawBoxF(f,  0.45f, 0.78f, -0.15f, 0.15f, 0.0f, 0.28f, skin);
  drawBoxF(f,  0.00f, 0.50f, -0.52f - sp, -0.30f, 0.0f, 0.15f, jacket);
  drawBoxF(f,  0.10f, 0.55f,  0.30f, 0.50f + sp, 0.0f, 0.15f, jacket);
}

static void drawLyingPerson(float x, float y, uint16_t jacket) {
  Frame f = makeFrame(x, y, 0x2000);
  if (f.cz < -2.0f || f.cz > 60.0f) return;
  drawBoxF(f, -0.9f, 0.9f, -0.32f, 0.32f, 0.0f, 0.35f, jacket);
  drawBoxF(f, 0.9f, 1.25f, -0.17f, 0.17f, 0.0f, 0.3f, COL_SKIN);
}

static void drawPickup(int idx, uint32_t nowMs) {
  WeaponId w; float x, y;
  if (idx < 0) { w = WPN_BAT; x = fq(wpX); y = fq(wpY); }
  else         { w = pickups[idx].w; x = fq(pickups[idx].x); y = fq(pickups[idx].y); }

  Frame base = makeFrame(x, y, 0);
  if (base.cz < -2.0f || base.cz > 60.0f) return;
  bool pulse = ((nowMs / 250UL) & 1UL) != 0;
  drawBoxF(base, -0.9f, 0.9f, -0.9f, 0.9f, 0.0f, 0.06f, pulse ? COL_YELLOW : rgb565(255, 170, 30));

  Frame f = makeFrame(x, y, (ang16)(nowMs * 24UL));
  f.baseH = 0.9f + 0.15f * sinf((float)nowMs * 0.006f);
  if (w == WPN_PISTOL)   drawWeaponModel(f, w, -0.4f, 0.0f, 0.0f, 1.6f, false);
  else if (w == WPN_SMG) drawWeaponModel(f, w, -0.3f, 0.0f, 0.0f, 1.3f, false);
  else                   drawWeaponModel(f, w, 0.0f, 0.0f, -0.5f, 1.3f, false);
}

// Tracer lies exactly on the aim line at gun height (z 1.30..1.40)
static void drawBullet(int idx) {
  const Bullet& b = bullets[idx];
  Frame f = makeFrame(fq(b.x), fq(b.y), b.hdg);
  if (f.cz < 0.5f || f.cz > 60.0f) return;
  drawBoxF(f, -0.7f, 0.7f, -0.05f, 0.05f, 1.30f, 1.40f, rgb565(255, 240, 130));
}

static void drawDebrisItem(int idx) {
  const Debris& d = debris[idx];
  Frame f = makeFrame(d.x, d.y, d.hdg);
  if (f.cz < -2.0f || f.cz > 50.0f) return;
  f.baseH = d.z - d.th * 0.5f;
  drawBoxF(f, -d.hl, d.hl, -d.hw, d.hw, 0.0f, d.th, d.color);
}

static void drawParticle(int idx, uint32_t nowMs) {
  const Particle& p = parts[idx];
  float cx, cz;
  camXZ(p.x, p.y, cx, cz);
  if (cz < NEARZ) return;
  float iz = FOCALF / cz;
  float sx = 120.0f + cx * iz;
  float sy = 120.0f + (CAM_ZF - p.z) * iz;
  float t = (float)(nowMs - p.born) / (float)(p.dieMs - p.born);
  if (t < 0.0f) t = 0.0f; if (t > 1.0f) t = 1.0f;
  float size; uint16_t col;
  if (p.kind == 0) {
    size = 0.75f - 0.45f * t;
    col = (t < 0.3f) ? rgb565(255, 232, 90) : ((t < 0.65f) ? rgb565(255, 128, 20) : rgb565(200, 40, 10));
  } else if (p.kind == 1) {
    size = 0.5f + 1.0f * t;
    uint8_t g = (uint8_t)(50 + 50 * t);
    col = rgb565(g, g, g + 4);
  } else {
    size = 0.12f;
    col = rgb565(255, 230, 120);
  }
  int sz = (int)(size * iz);
  if (sz < 1) sz = 1;
  if (sz > 30) sz = 30;
  uint8_t fg = fogFor((int32_t)cz);
  if (fg) col = mix565(col, COL_HAZE, fg);
  int x = (int)sx - sz / 2, y = (int)sy - sz / 2;
  if (p.kind == 1) fillRectDither((int16_t)x, (int16_t)y, (int16_t)sz, (int16_t)sz, col);
  else             fillRectBuf((int16_t)x, (int16_t)y, (int16_t)sz, (int16_t)sz, col);
}

// ============================================================================
// 10. DRAW QUEUE (painter's algorithm: far -> near), SKY, GROUND, RAIN
// ============================================================================
static void queueItem(float d2, uint8_t type, int a, int b, int h) {
  if (drawCount >= DRAW_MAX) return;
  DrawItem it;
  it.key = (int32_t)(d2 * 16.0f);
  it.type = type;
  it.a = (int16_t)a; it.b = (int16_t)b; it.h = (uint8_t)h;
  int i = drawCount++;
  while (i > 0 && drawList[i - 1].key < it.key) { drawList[i] = drawList[i - 1]; i--; }
  drawList[i] = it;
}

static void queueDynamic(float wx, float wy, uint8_t type, int a, float zMax) {
  float dx = wx - camXf, dy = wy - camYf;
  float zc = dx * camFxf + dy * camFyf;
  float xc = dx * camRxf + dy * camRyf;
  if (zc < -4.0f || zc > zMax) return;
  if (fabsf(xc) > zc + 6.0f) return;
  queueItem(dx * dx + dy * dy, type, a, 0, 0);
}

static void queueScene(uint32_t nowMs) {
  int32_t pbx = (int32_t)(player.x >> 20), pby = (int32_t)(player.y >> 20);
  for (int oy = -4; oy <= 4; oy++) {
    for (int ox = -4; ox <= 4; ox++) {
      int32_t bx = pbx + ox, by = pby + oy;
      uint8_t h = blockHeight(bx, by);
      if (!h) continue;
      float x0 = (float)(bx * 16 + 4), y0 = (float)(by * 16 + 4);
      float dxc = x0 + 4.0f - camXf, dyc = y0 + 4.0f - camYf;
      float zc = dxc * camFxf + dyc * camFyf;
      float xc = dxc * camRxf + dyc * camRyf;
      if (zc < -7.0f || zc > 70.0f) continue;
      if (fabsf(xc) > zc + 14.0f) continue;
      float nx = camXf < x0 ? x0 : (camXf > x0 + 8.0f ? x0 + 8.0f : camXf);
      float ny = camYf < y0 ? y0 : (camYf > y0 + 8.0f ? y0 + 8.0f : camYf);
      queueItem((camXf - nx) * (camXf - nx) + (camYf - ny) * (camYf - ny), IT_BLDG, (int)bx, (int)by, h);
    }
  }
  for (int i = 0; i < MAX_WORLD_CARS; i++)
    if (worldCars[i].alive) queueDynamic(fq(worldCars[i].x), fq(worldCars[i].y), IT_CAR, i, 62.0f);

  // pedestrians: distance-culled with the adaptive range, hard-capped at 28 per frame
  int pedQueued = 0;
  for (int i = 0; i < MAX_PEDS && pedQueued < 28; i++) {
    if (peds[i].st == 0) continue;
    int before = drawCount;
    queueDynamic(fq(peds[i].x), fq(peds[i].y), IT_PED, i, pedRange);
    if (drawCount != before) pedQueued++;
  }

  if (spankDealerAlive) queueDynamic(fq(dealerX), fq(dealerY), IT_DEALER, 0, 60.0f);
  else if (nowMs - dealerDeadMs < 4000UL) queueDynamic(fq(dealerX), fq(dealerY), IT_DEAD, 0, 60.0f);
  if (!player.inCar && !player.dead) queueDynamic(fq(player.x), fq(player.y), IT_PLAYER, 0, 60.0f);
  for (int i = 0; i < NUM_PICKUPS; i++)
    if (pickups[i].active) queueDynamic(fq(pickups[i].x), fq(pickups[i].y), IT_PICKUP, i, 60.0f);
  if (currentMission == MSN_SPANK && missionStep == 0) queueDynamic(fq(wpX), fq(wpY), IT_PICKUP, -1, 60.0f);
  for (int i = 0; i < MAX_BULLETS; i++)
    if (bullets[i].alive) queueDynamic(fq(bullets[i].x), fq(bullets[i].y), IT_BULLET, i, 60.0f);
  for (int i = 0; i < MAX_DEBRIS; i++)
    if (debris[i].active) queueDynamic(debris[i].x, debris[i].y, IT_DEBRIS, i, 50.0f);
  for (int i = 0; i < MAX_PARTS; i++)
    if (parts[i].alive) queueDynamic(parts[i].x, parts[i].y, IT_PART, i, 55.0f);
}

static void flushItems(uint32_t nowMs) {
  for (int i = 0; i < drawCount; i++) {
    const DrawItem& d = drawList[i];
    switch (d.type) {
      case IT_BLDG:   drawBuilding(d.a, d.b, d.h); break;
      case IT_CAR:    drawCar(d.a, nowMs); break;
      case IT_DEALER: drawPerson(fq(dealerX), fq(dealerY), 0, COL_DEALER, COL_PANTS, COL_SKIN, false, false, false, WPN_FISTS, nowMs); break;
      case IT_DEAD:   drawLyingPerson(fq(dealerX), fq(dealerY), COL_DEALER); break;
      case IT_PLAYER: drawPerson(fq(player.x), fq(player.y), player.heading, COL_JACKET, COL_PANTS, COL_SKIN,
                                 player.moving, player.flailing, true, player.weapon, nowMs); break;
      case IT_PICKUP: drawPickup(d.a, nowMs); break;
      case IT_BULLET: drawBullet(d.a); break;
      case IT_PED:    if (peds[d.a].st == 2) drawDeadPed(peds[d.a], nowMs);
                      else if (peds[d.a].st == 1) drawPedAlive(peds[d.a], nowMs);
                      break;
      case IT_DEBRIS: drawDebrisItem(d.a); break;
      case IT_PART:   drawParticle(d.a, nowMs); break;
      default: break;
    }
  }
  drawCount = 0;
}

static void renderSky() {
  for (int16_t y = 0; y < HORIZON_Y; y += 8) {
    uint8_t t = (uint8_t)((y * 32) / HORIZON_Y);
    fillRectBuf(0, y, SCREEN_W, 8, mix565(COL_SKY_TOP, COL_HAZE, t));
  }
}

static void renderGround() {
  fillRectBuf(0, HORIZON_Y, SCREEN_W, 5, COL_HAZE);
  const uint16_t base[6] = {COL_WATER, COL_ROAD, COL_SIDEWALK, COL_GRASS, COL_BLDG_BASE, rgb565(214, 184, 70)};
  uint16_t pal[6];
  for (int16_t y = HORIZON_Y + 5; y < SCREEN_H; y++) {
    int32_t dy = y - HORIZON_Y;
    q16 zq = (q16)(((int64_t)fromQ16(CAM_Z) * FOCAL * 65536) / dy);
    uint8_t t = fogFor(fromQ16(zq));
    for (int k = 0; k < 6; k++) pal[k] = t ? mix565(base[k], COL_HAZE, t) : base[k];
    bool lineOn = fromQ16(zq) < 22;

    q16 lat0 = (q16)(((int64_t)zq * -118) / 120);
    q16 step = zq / 30;
    q16 wx = cam.x + q16Mul(cam.fx, zq) + q16Mul(cam.rx, lat0);
    q16 wy = cam.y + q16Mul(cam.fy, zq) + q16Mul(cam.ry, lat0);
    q16 sx = q16Mul(cam.rx, step), sy = q16Mul(cam.ry, step);

    uint32_t* row = (uint32_t*)&frameBuf[(int32_t)y * SCREEN_W];
    for (int i = 0; i < 60; i++) {
      int32_t gxv = wx >> 18, gyv = wy >> 18;
      uint8_t k = tileAtGrid(gxv, gyv);
      uint32_t c = pal[k];
      if (lineOn && k == TILE_ROAD) {
        bool roadX = (gxv & 3) == 0, roadY = (gyv & 3) == 0;
        if (roadX != roadY) {
          int32_t across = roadX ? ((wx >> 14) & 15) : ((wy >> 14) & 15);
          int32_t along  = roadX ? ((wy >> 16) & 3)  : ((wx >> 16) & 3);
          if ((across == 7 || across == 8) && along < 2) c = pal[5];
        }
      }
      c |= c << 16;
      row[i * 2] = c;
      row[i * 2 + 1] = c;
      wx += sx; wy += sy;
    }
  }
}

// light drizzle streaks (matches the rainy GTA III reference); ~44 tiny rects
static void renderRain(uint32_t nowMs) {
  const uint16_t c = rgb565(176, 186, 198);
  for (int i = 0; i < 44; i++) {
    uint32_t sd = (uint32_t)(i + 1) * 2654435761u;
    int y = (int)(((sd >> 9) % 240u) + (nowMs * (3u + (sd & 3u))) / 8u) % 240;
    int x = (int)(((sd >> 17) % 240u) + (uint32_t)y / 8u) % 240;
    fillRectBuf((int16_t)x, (int16_t)y, 1, 6, c);
  }
}

// ============================================================================
// 11. RADAR (circular, heading-up) & HUD (GTA III layout)
// ============================================================================
static void ringSpans(int16_t cx, int16_t cy, float R, float r, uint16_t col) {
  for (int dy = -(int)R; dy <= (int)R; dy++) {
    float ho = sqrtf(R * R - (float)(dy * dy));
    float t = r * r - (float)(dy * dy);
    int xo = (int)ho;
    if (t > 0.0f) {
      int xi = (int)sqrtf(t);
      fillRectBuf(cx - xo, cy + dy, xo - xi + 1, 1, col);
      fillRectBuf(cx + xi, cy + dy, xo - xi + 1, 1, col);
    } else {
      fillRectBuf(cx - xo, cy + dy, 2 * xo + 1, 1, col);
    }
  }
}

static void renderMiniMap() {
  const int16_t cx = 33, cy = 205;
  const int R = 26;
  q16 fx = cosA(player.heading), fy = sinA(player.heading);
  q16 rx = cosA((ang16)(player.heading + ANG_90)), ry = sinA((ang16)(player.heading + ANG_90));

  ringSpans(cx, cy, (float)(R + 4), 0.0f, 0x0000);              // black bezel disc

  const uint16_t cRoad = rgb565(215, 215, 220), cWalk = rgb565(70, 72, 78);
  const uint16_t cGrass = rgb565(30, 52, 34), cBld = rgb565(16, 16, 20), cWater = rgb565(24, 48, 90);
  for (int16_t v = -R; v < R; v += 2) {
    for (int16_t u = -R; u < R; u += 2) {
      int du = u + 1, dv = -(v + 1);                              // pixel offset: right, forward
      if (du * du + dv * dv > R * R) continue;
      q16 wx = player.x + q16Mul(fx, (q16)(dv * 98304)) + q16Mul(rx, (q16)(du * 98304));   // 1.5 units/pixel
      q16 wy = player.y + q16Mul(fy, (q16)(dv * 98304)) + q16Mul(ry, (q16)(du * 98304));
      uint16_t c;
      switch (tileAtWorld(wx, wy)) {
        case TILE_ROAD:     c = cRoad;  break;
        case TILE_SIDEWALK: c = cWalk;  break;
        case TILE_GRASS:    c = cGrass; break;
        case TILE_BUILDING: c = cBld;   break;
        default:            c = cWater; break;
      }
      fillRectBuf(cx + u, cy + v, 2, 2, c);
    }
  }
  ringSpans(cx, cy, (float)(R + 2), (float)(R + 1), COL_WHITE);  // thin white rim

  // objective marker: small yellow plus, clamped to the rim
  float dxf = fq(wpX - player.x), dyf = fq(wpY - player.y);
  float right = (dxf * fq(rx) + dyf * fq(ry)) / 1.5f;
  float fwd   = (dxf * fq(fx) + dyf * fq(fy)) / 1.5f;
  float len = sqrtf(right * right + fwd * fwd);
  float lim = (float)(R - 3);
  if (len > lim) { right *= lim / len; fwd *= lim / len; }
  int bx = cx + (int)right, by = cy - (int)fwd;
  fillRectBuf((int16_t)(bx - 1), (int16_t)by, 3, 1, COL_WAYPOINT);
  fillRectBuf((int16_t)bx, (int16_t)(by - 1), 1, 3, COL_WAYPOINT);

  // player arrow
  fillRectBuf(cx, cy - 3, 1, 1, COL_WHITE);
  fillRectBuf(cx - 1, cy - 2, 3, 1, COL_WHITE);
  fillRectBuf(cx - 2, cy - 1, 5, 2, COL_WHITE);
}

static void drawWeaponIcon(int16_t ox, int16_t oy, WeaponId w) {
  fillRectBuf(ox - 1, oy - 1, 46, 36, COL_WHITE);
  fillRectBuf(ox, oy, 44, 34, rgb565(22, 24, 34));

  const uint16_t skin = rgb565(232, 182, 142), skinD = rgb565(168, 108, 78), sleeve = rgb565(44, 74, 150);
  const uint16_t steel = rgb565(150, 156, 168), steelHi = rgb565(210, 216, 226), dark = rgb565(48, 50, 58);
  const uint16_t grip = rgb565(110, 70, 40), wood = rgb565(186, 128, 62), tape = rgb565(40, 40, 46);

  switch (w) {
    case WPN_BAT:
      for (int i = 0; i < 30; i++) {
        int t = (i < 7) ? 2 : 3 + (i - 7) / 8;
        fillRectBuf(ox + 5 + i, oy + 26 - (i * 20) / 30, 2, t, (i < 7) ? tape : wood);
      }
      fillRectBuf(ox + 3, oy + 26, 3, 4, tape);
      break;
    case WPN_PISTOL:
      fillRectBuf(ox + 7, oy + 9, 27, 7, steel);
      fillRectBuf(ox + 9, oy + 8, 23, 1, steelHi);
      fillRectBuf(ox + 34, oy + 10, 4, 4, dark);
      fillRectBuf(ox + 8, oy + 16, 9, 13, grip);
      fillRectBuf(ox + 18, oy + 16, 9, 1, dark);
      fillRectBuf(ox + 18, oy + 16, 1, 5, dark);
      fillRectBuf(ox + 18, oy + 20, 6, 1, dark);
      fillRectBuf(ox + 30, oy + 7, 2, 2, dark);
      break;
    case WPN_SMG:
      fillRectBuf(ox + 8, oy + 10, 28, 7, dark);
      fillRectBuf(ox + 10, oy + 9, 24, 1, steel);
      fillRectBuf(ox + 36, oy + 12, 6, 3, steel);
      fillRectBuf(ox + 16, oy + 17, 5, 13, steel);
      fillRectBuf(ox + 26, oy + 17, 5, 9, grip);
      fillRectBuf(ox + 2, oy + 11, 6, 4, grip);
      fillRectBuf(ox + 14, oy + 7, 6, 2, dark);
      break;
    default:
      for (int i = 0; i < 4; i++) fillRectBuf(ox + 9 + i * 6, oy + 5, 5, 8, skin);
      fillRectBuf(ox + 9, oy + 11, 23, 16, skin);
      for (int i = 1; i < 4; i++) fillRectBuf(ox + 8 + i * 6, oy + 7, 1, 10, skinD);
      fillRectBuf(ox + 5, oy + 17, 14, 6, skin);
      fillRectBuf(ox + 5, oy + 22, 14, 1, skinD);
      fillRectBuf(ox + 10, oy + 27, 21, 6, sleeve);
      break;
  }
}

static void drawHeart(int16_t x, int16_t y, uint16_t col) {
  static const uint8_t H[6] = {0x36, 0x7F, 0x7F, 0x3E, 0x1C, 0x08};
  for (int r = 0; r < 6; r++)
    for (int k = 0; k < 7; k++)
      if (H[r] & (1 << (6 - k))) fillRectBuf((int16_t)(x + k), (int16_t)(y + r), 1, 1, col);
}

// reticle sits where the bullet line ends up on screen (centre line, gun height, 24 units out)
static void drawCrosshair() {
  if (player.inCar || player.dead) return;
  if (player.weapon != WPN_PISTOL && player.weapon != WPN_SMG) return;
  int x = 120;
  int y = (int)(120.0f + (CAM_ZF - 1.35f) * FOCALF / (camBackF + 24.0f));
  const uint16_t c = COL_WHITE;
  fillRectBuf((int16_t)(x - 7), (int16_t)y, 4, 1, c);
  fillRectBuf((int16_t)(x + 4), (int16_t)y, 4, 1, c);
  fillRectBuf((int16_t)x, (int16_t)(y - 7), 1, 4, c);
  fillRectBuf((int16_t)x, (int16_t)(y + 4), 1, 4, c);
  fillRectBuf((int16_t)x, (int16_t)y, 1, 1, COL_RED);
}

static void renderHUD(uint32_t fpsVal, uint32_t frameUs, uint32_t nowMs) {
  char buf[24];
  snprintf(buf, sizeof(buf), "FPS:%lu", (unsigned long)fpsVal);
  drawText(6, 6, buf, COL_RED, 2);

  drawCrosshair();
  renderMiniMap();

  // --- top-right cluster like GTA III: clock / money / hearts, weapon box far right ---
  uint32_t gm = (17u * 60u + 53u + nowMs / 2000UL);
  snprintf(buf, sizeof(buf), "%02u:%02u", (unsigned)((gm / 60u) % 24u), (unsigned)(gm % 60u));
  drawText(126, 4, buf, COL_WHITE, 2);

  snprintf(buf, sizeof(buf), "$%08ld", (long)player.money);
  drawText(132, 20, buf, rgb565(80, 200, 80), 1);

  drawHeart(122, 31, rgb565(80, 210, 80));                         // armour
  snprintf(buf, sizeof(buf), "%d", (int)player.armor);
  drawText(131, 30, buf, rgb565(80, 210, 80), 1);
  drawHeart(156, 31, rgb565(255, 140, 30));                        // health
  snprintf(buf, sizeof(buf), "%d", (int)(player.health < 0 ? 0 : player.health));
  drawText(165, 30, buf, rgb565(255, 140, 30), 1);

  drawWeaponIcon(192, 3, player.weapon);

  if (!player.inCar) {
    if (player.weapon != WPN_FISTS) {
      snprintf(buf, sizeof(buf), "%d", (int)player.ammo[player.weapon]);
      drawText(196, 41, buf, COL_WHITE, 1);
    }
  } else if (player.activeCarIdx >= 0) {
    WorldCar& car = worldCars[player.activeCarIdx];
    snprintf(buf, sizeof(buf), "N2O:%d", (int)fromQ16(car.nitro));
    drawText(150, 44, buf, car.nitroSpent ? COL_RED : COL_NITRO, 1);
    snprintf(buf, sizeof(buf), "SPD:%d", (int)(fromQ16(absq(car.speed)) * 4));
    drawText(150, 54, buf, COL_WHITE, 1);
    if (car.onFire && ((nowMs / 250UL) & 1UL)) drawText(120, 66, "ENGINE FIRE", COL_RED, 1);
  }

  if (frameUs > FRAME_BUDGET_US) drawText(6, 26, "SLOW", COL_RED, 1);

  if (nowMs < popupUntilMs) {
    int16_t w = (int16_t)strlen(popupText) * 12;
    int16_t x = (SCREEN_W - w) / 2;
    drawText(x + 2, 172, popupText, 0x0000, 2);
    drawText(x, 170, popupText, rgb565(255, 226, 150), 2);
  }

  if (player.dead) drawText(48, 100, "WASTED", COL_RED, 4);
}

// ============================================================================
// 12. SETUP & MAIN LOOP
// ============================================================================
static void spawnCar(int idx, uint8_t model, int32_t x, int32_t y, ang16 h) {
  WorldCar c;
  memset(&c, 0, sizeof(c));
  c.alive = true;
  c.model = (VehicleModelId)model;
  c.x = toQ16(x); c.y = toQ16(y);
  c.heading = h;
  c.nitro = toQ16(100);
  worldCars[idx] = c;
}

void setup() {
  Serial.begin(115200);
  pinMode(BTN_LEFT, INPUT_PULLUP);
  pinMode(BTN_RIGHT, INPUT_PULLUP);
  pinMode(BTN_INTERACT, INPUT_PULLUP);
  pinMode(BTN_ACCEL, INPUT_PULLUP);
  pinMode(BTN_DECEL, INPUT_PULLUP);

  rngState = (uint32_t)micros() | 1u;
  initTrigTables();
  initST7789();

  memset(chunkPool, 0, sizeof(chunkPool));
  memset(worldCars, 0, sizeof(worldCars));
  memset(bullets, 0, sizeof(bullets));
  memset(peds, 0, sizeof(peds));
  memset(parts, 0, sizeof(parts));
  memset(debris, 0, sizeof(debris));

  spawnCar(0, VEH_BANSHEE,        66,  14, 16384);
  spawnCar(1, VEH_STALLION,       82, -14, 49152);
  spawnCar(2, VEH_POLICE_CAR,     98,  34, 16384);
  spawnCar(3, VEH_TAXI,           82,  50, 16384);
  spawnCar(4, VEH_AMBULANCE,      66, -14, 49152);
  spawnCar(5, VEH_BUS,            98, -30, 16384);
  spawnCar(6, VEH_YAKUZA_STINGER, 66,  34, 16384);   // reference-image sports car

  pickups[0] = Pickup{true, WPN_PISTOL, toQ16(66), toQ16(-4), 0, 24};
  pickups[1] = Pickup{true, WPN_SMG,    toQ16(66), toQ16(26), 0, 60};

  memset(&player, 0, sizeof(player));
  player.owned[WPN_FISTS] = true;
  player.weapon = WPN_FISTS;

  respawnPlayer();
  syncMissionWaypoint();
  updateChunkStreaming(player.x >> 21, player.y >> 21);

  // initial crowd
  for (int i = 0; i < MAX_PEDS; i++)
    for (int t = 0; t < 40; t++)
      if (pedTrySpawn(peds[i], 8.0f, 50.0f)) break;
}

void loop() {
  uint32_t t0 = micros();
  uint32_t nowMs = millis();

  static uint32_t lastT0 = 0, lastFrameUs = 33000, lastLogMs = 0, frameNo = 0;
  static uint8_t lastDistrict = 255;
  uint32_t rawDtUs = lastT0 ? (t0 - lastT0) : 33000UL;
  lastT0 = t0;
  frameNo++;
  if (rawDtUs < 2000UL) rawDtUs = 2000UL;
  if (rawDtUs > 100000UL) rawDtUs = 100000UL;
  q16 dt = (q16)(((uint64_t)rawDtUs * 65536ULL) / 1000000ULL);
  float dtf = (float)rawDtUs * 1e-6f;

  // adaptive crowd LOD: shrink the pedestrian draw range if the last frame ran long
  if (lastFrameUs > 43000UL)      { pedRange -= 3.0f; }
  else if (lastFrameUs < 36000UL) { pedRange += 1.0f; }
  if (pedRange < 14.0f) pedRange = 14.0f;
  if (pedRange > 44.0f) pedRange = 44.0f;
  pedNear = pedRange * 0.4f;
  bool allowFx = lastFrameUs < 44000UL;

  // --- Stage 1: input, physics, streaming ---
  uint32_t tS1 = micros();
  bool leftDown  = (digitalRead(BTN_LEFT)  == LOW);
  bool rightDown = (digitalRead(BTN_RIGHT) == LOW);
  bool accelDown = (digitalRead(BTN_ACCEL) == LOW);
  bool decelDown = (digitalRead(BTN_DECEL) == LOW);
  int steer = (rightDown ? 1 : 0) - (leftDown ? 1 : 0);

  stepInteractButton(nowMs, dt);
  player.moving = false;

  if (player.dead) {
    if (nowMs - player.deadTimeMs > 2000UL) respawnPlayer();
  } else if (player.inCar && player.activeCarIdx >= 0) {
    WorldCar& car = worldCars[player.activeCarIdx];
    const VehicleSpec& spec = VEHICLE_ROSTER[car.model];
    q16 absSpd = absq(car.speed);

    if (steer) {
      q16 f = absSpd >= toQ16(8) ? Q16_ONE : q16Div(absSpd, toQ16(8));
      int32_t turn = (int32_t)(((int64_t)spec.turnRate * 5632 * dt) >> 16);
      turn = (int32_t)(((int64_t)turn * f) >> 16);
      if (car.speed < 0) turn = -turn;
      car.heading = (ang16)(car.heading + steer * turn);
    }

    if (accelDown) car.speed += q16Mul(spec.accel, dt);
    if (decelDown) {
      q16 b = q16Mul(spec.accel, dt);
      car.speed -= (car.speed > 0) ? b * 2 : b;
    }
    if (!accelDown && !decelDown) {
      q16 drag = dt + (dt >> 1);
      if (drag > Q16_ONE) drag = Q16_ONE;
      car.speed -= q16Mul(car.speed, drag);
    }
    q16 maxSpd = spec.maxSpeed + (nitroActive ? toQ16(14) : 0);
    if (car.speed > maxSpd) car.speed = maxSpd;
    if (car.speed < -spec.maxSpeed / 2) car.speed = -spec.maxSpeed / 2;

    q16 stepLen = q16Mul(car.speed, dt);
    q16 nx = car.x + q16Mul(cosA(car.heading), stepLen);
    q16 ny = car.y + q16Mul(sinA(car.heading), stepLen);
    q16 probe = car.speed >= 0 ? toQ16(2) : -toQ16(2);
    q16 fx = nx + q16Mul(cosA(car.heading), probe);
    q16 fy = ny + q16Mul(sinA(car.heading), probe);
    if (blockedForCar(nx, ny) || blockedForCar(fx, fy)) {
      int32_t impact = fromQ16(absSpd);
      if (impact > 8) damagePlayer((int)(impact / 4), nowMs);
      if (impact >= 5) {
        // which corner took the hit: probe left/right of the nose
        q16 wxq = -sinA(car.heading), wyq = cosA(car.heading);
        q16 side = 58982;                                   // 0.9 units
        bool leftHit  = blockedForCar(fx - q16Mul(wxq, side), fy - q16Mul(wyq, side));
        bool rightHit = blockedForCar(fx + q16Mul(wxq, side), fy + q16Mul(wyq, side));
        applyCollisionDamage(car, impact, car.speed >= 0, leftHit, rightHit, nowMs);
      }
      car.speed = -car.speed / 3;
    } else {
      car.x = nx; car.y = ny;
    }
    player.x = car.x; player.y = car.y; player.heading = car.heading;
    if (absSpd > toQ16(2)) pedsHitByCar(car, nowMs);       // run people over
  } else {
    int32_t turn = (int32_t)(((int64_t)5 * 5632 * dt) >> 16);
    player.heading = (ang16)(player.heading + steer * turn);

    q16 spd = 0;
    if (player.flailing) spd = accelDown ? toQ16(3) : 0;
    else if (accelDown)  spd = toQ16(7);
    else if (decelDown)  spd = -toQ16(5);
    player.moving = (spd != 0);

    q16 stepLen = q16Mul(spd, dt);
    q16 nx = player.x + q16Mul(cosA(player.heading), stepLen);
    q16 ny = player.y + q16Mul(sinA(player.heading), stepLen);
    if (tileAtWorld(nx, player.y) != TILE_BUILDING) player.x = nx;
    if (tileAtWorld(player.x, ny) != TILE_BUILDING) player.y = ny;

    bool inWater = (tileAtWorld(player.x, player.y) == TILE_WATER);
    if (inWater && !player.flailing) { player.flailing = true; player.flailStartMs = nowMs; }
    else if (!inWater)               { player.flailing = false; }
    if (player.flailing && nowMs - player.flailStartMs > 3000UL) {
      player.flailing = false;
      killPlayer(nowMs);
    }
  }

  if (!player.dead) { updatePickups(nowMs); advanceMission(); }
  updateBullets(dt, nowMs);
  updateCars(dtf, nowMs, allowFx);
  updatePeds(dt, nowMs, frameNo);
  updateParts(dtf, nowMs);
  updateDebris(dtf, nowMs);

  updateChunkStreaming(player.x >> 21, player.y >> 21);

  uint8_t dnow = districtAtGrid(gridOf(player.x));
  if (dnow != lastDistrict) { lastDistrict = dnow; showPopup(DISTRICT_NAME[dnow]); }
  uint32_t stage1Us = micros() - tS1;

  // --- Stage 2/3: camera, ground, sorted 3D geometry ---
  uint32_t tS23 = micros();
  cam.heading = player.heading;
  cam.fx = cosA(cam.heading);
  cam.fy = sinA(cam.heading);
  cam.rx = cosA((ang16)(cam.heading + ANG_90));
  cam.ry = sinA((ang16)(cam.heading + ANG_90));
  q16 back = player.inCar ? toQ16(11) : toQ16(8);
  camBackF = player.inCar ? 11.0f : 8.0f;
  cam.x = player.x - q16Mul(cam.fx, back);
  cam.y = player.y - q16Mul(cam.fy, back);

  camXf = fq(cam.x);  camYf = fq(cam.y);
  camFxf = fq(cam.fx); camFyf = fq(cam.fy);
  camRxf = fq(cam.rx); camRyf = fq(cam.ry);

  renderSky();
  renderGround();
  queueScene(nowMs);
  flushItems(nowMs);
  if (lastFrameUs < 43000UL) renderRain(nowMs);
  uint32_t stage23Us = micros() - tS23;

  uint32_t fpsVal = lastFrameUs ? (1000000UL / lastFrameUs) : 0;
  if (fpsVal > 99) fpsVal = 99;
  renderHUD(fpsVal, lastFrameUs, nowMs);

  // --- Stage 4: push frame ---
  uint32_t tS4 = micros();
  pushFrameST7789();
  uint32_t stage4Us = micros() - tS4;

  lastFrameUs = micros() - t0;
  if (nowMs - lastLogMs >= 1000UL) {
    lastLogMs = nowMs;
    Serial.printf("t1=%luus t23=%luus t4=%luus total=%luus pedRange=%d\n",
                  (unsigned long)stage1Us, (unsigned long)stage23Us,
                  (unsigned long)stage4Us, (unsigned long)lastFrameUs, (int)pedRange);
  }
}