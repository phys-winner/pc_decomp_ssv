/* Solo Deadline. Keep a separate mode name through the Quick Play and results
 * paths. Use the existing lap, countdown and end-game components, so pause,
 * replay speed and frame rate obey the same simulation clock as Survival. */
#include "host.h"
#include <strings.h>
#include <string.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>
#include <math.h>
#include "ss_modes_tuning.h"
#include "ss_pad_labels.h"

int ss_modes_enabled(void);
int ss_modes_has_sound(void);
int ss_split_state(void);
float ss_modes_route(uint32_t key, float points[64][3], unsigned *count, float *normal, float *drift);

static _Atomic int active;
static _Atomic int survival;
static _Atomic int onslaught_active;
_Atomic int ss_modes_drawing;
static _Atomic int expired;
static float limit;
static int last_second;
static float points[64][3], freeze, normal_bonus, drift_bonus, notice;
static unsigned count;
static uint64_t collected;
static uint32_t route;
static double elapsed;
static _Atomic int finished;
static pthread_mutex_t scene_lock = PTHREAD_MUTEX_INITIALIZER;
static float visible[64][3];
static unsigned nvisible;
static int drift_notice;
static float previous_position[3];
static int previous_position_valid;

/* The Audio mount indexes the shipped banks. The add-on banks are ordinary
 * Data mount files, also when the host serves them from a stored ZIP. Resolve
 * only this new bank through Data before the game's normal stream open.
 * Existence checks and the project/sample loaders then use the same mount. */
void ss_modes_audio_mount(void (*lifted)(void))
{
    uint32_t slot = g_esp + 4, path = MEM32(slot);
    int redirected = 0;
    static const char prefix[] = "Audio(noassert)|Audio/Release/Menu/DLCMenu";
    if (path && ss_modes_enabled() && !strncasecmp((const char *)GPTR(path), prefix, sizeof prefix - 1)) {
        const char *suffix = (const char *)GPTR(path) + sizeof prefix - 1;
        int index = !strcasecmp(suffix, ".fev") ? 0 : !strcasecmp(suffix, ".fsb") ? 1 : -1;
        static uint32_t names[2];
        if (index >= 0) {
            if (!names[index]) names[index] = void_gstrdup(index ?
                "data(noassert)|Audio/Release/Menu/DLCMenu.fsb" : "data(noassert)|Audio/Release/Menu/DLCMenu.fev");
            if (names[index]) { MEM32(slot) = names[index]; redirected = 1; }
        }
    }
    lifted();
    if (redirected) MEM32(slot) = path;
}

/* PC 7F598F loads Menu/Menu through the event project loader. 4705CD
 * plays a 2D one-shot, then releases the handle. Use the same path for
 * both effects, including the game's mixer, volumes and pause handling. */
static void pickup_sound(int drift)
{
    static int loaded;
    static uint32_t events[2], handle;
    if (loaded < 0 || MEM8(0xd70bdc) || !MEM32(0xd70be4) || !MEM32(0xd7759c)) return;
    uint32_t eax = g_eax, ecx = g_ecx, edx = g_edx;
    if (!loaded) {
        loaded = -1;
        if (!ss_modes_has_sound()) {
            void_log("[modes] DLCMenu project absent");
            return;
        }
        /* Keep the game's 4022C0 existence check. A loose file alone
         * does not guarantee that the guest audio mount can see it. */
        uint32_t bank = void_gstrdup("Menu/DLCMenu");
        if (bank && (void_call_guest(0x7f2f50, 1, &bank, 1) & 255)) {
            events[0] = void_gstrdup("DLCMenu/TrialPlus/Pickup");
            events[1] = void_gstrdup("DLCMenu/TrialPlus/PickupWithDrift");
            handle = void_galloc(16);
            if (events[0] && events[1] && handle) loaded = 1;
        }
        void_log("[modes] DLCMenu load %d", loaded);
    }
    if (loaded > 0 && drift >= 0) {
        uint32_t args[] = { handle, events[!!drift], 0, 1, 0 };
        void_call_guest(0x7837e0, 5, args, 0);
        void_log("[modes] FMOD pickup drift %d handle %08x", drift, MEM32(handle));
        void_call_guest_this(0x78fc70, handle, 0, NULL);
    }
    g_eax = eax; g_ecx = ecx; g_edx = edx;
}

static uint32_t read_ptr(uint32_t p)
{
    return p && p < GUEST_USER_TOP - 4 && void_vm_readable(p, 4) ? MEM32(p) : 0;
}

static int local_setup(uint32_t setup);
#include "ss_modes_audio.inc"
#include "ss_modes_air.inc"

/* Scoring::cScoreDrifting::Update (vtable C22EB8 + 8) decides whether a
 * drift is active, including the game's speed/wreck tests. Pair the scorer
 * with the solo car by the same world coordinates used for drift distance
 * in 824790. Dummy target slots must never supply a drift to the local car. */
static struct { uint32_t self; float xyz[3]; int drifting; } scores[8];

void ss_modes_drift(void (*lifted)(void))
{
    if (!active) { lifted(); return; }
    uint32_t self = g_ecx, input = MEM32(g_esp + 8);
    lifted();
    if (!active) return;
    for (unsigned i = 0; i < 8; ++i) {
        if (scores[i].self && scores[i].self != self) continue;
        scores[i].self = self;
        memcpy(scores[i].xyz, GPTR(input + 12), 12);
        scores[i].drifting = MEM8(self + 0x40) != 0;
        return;
    }
}

static void pickups(void)
{
    uint32_t world = read_ptr(0xd5a1c8), manager = read_ptr(world + 0xbc);
    uint32_t player = read_ptr(read_ptr(world + 0x14) + 0xd0);
    uint32_t drivers = read_ptr(manager + 0x18);
    if (!drivers || player >= read_ptr(manager + 0x14) || player >= 32) return;
    uint32_t driver = read_ptr(drivers + 4 * player);
    uint32_t plan = read_ptr(read_ptr(driver + 0x18)), input = read_ptr(plan + 0x1c);
    if (!input || !void_vm_readable(input, 20)) return;
    float x = MEMF(input + 8), y = MEMF(input + 12), z = MEMF(input + 16);
    if (!isfinite(x) || !isfinite(y) || !isfinite(z)) {
        previous_position_valid = 0;
        return;
    }
    int sliding = 0;
    float nearest = INFINITY;
    for (unsigned i = 0; i < 8 && scores[i].self; ++i) {
        float a = x - scores[i].xyz[0], b = y - scores[i].xyz[1], c = z - scores[i].xyz[2];
        float dist = a*a + b*b + c*c;
        if (dist < nearest) { nearest = dist; sliding = scores[i].drifting; }
    }
    if (nearest > ss_modes_tuning.drift_match_radius * ss_modes_tuning.drift_match_radius) sliding = 0;
    float dx = x - previous_position[0], dy = y - previous_position[1], dz = z - previous_position[2];
    float segment = dx*dx + dy*dy + dz*dz;
    int sweep = previous_position_valid && segment > 0 &&
        segment <= ss_modes_tuning.pickup_segment_max * ss_modes_tuning.pickup_segment_max;
    float next[64][3];
    unsigned n = 0;
    for (unsigned i = 0; i < count; ++i) {
        uint64_t bit = UINT64_C(1) << i;
        if (collected & bit) continue;
        const float *p = points[i];
        float u = p[0] - x, v = p[1] - y, w = p[2] - z;
        float d2 = u*u + v*v + w*w;
        float contact = d2;
        if (sweep) {
            float t = fmaxf(0, fminf(1, -(u*dx + v*dy + w*dz) / segment));
            float a = u + t*dx, b = v + t*dy, c = w + t*dz;
            contact = a*a + b*b + c*c;
        }
        if (contact < ss_modes_tuning.pickup_radius * ss_modes_tuning.pickup_radius) {
            collected |= bit;
            float bonus = sliding ? drift_bonus : normal_bonus;
            notice += bonus;
            drift_notice = sliding;
            freeze += bonus;
            void_log("[modes] pickup %u bonus %.2f drift %d scorer distance %.2f", i, bonus, sliding, sqrtf(nearest));
            continue;
        }
        if (d2 <= ss_modes_tuning.pickup_visibility * ss_modes_tuning.pickup_visibility)
            memcpy(next[n++], p, sizeof next[0]);
    }
    previous_position[0] = x; previous_position[1] = y; previous_position[2] = z;
    previous_position_valid = 1;
    pthread_mutex_lock(&scene_lock);
    memcpy(visible, next, n * sizeof next[0]);
    nvisible = n;
    pthread_mutex_unlock(&scene_lock);
    ss_modes_drawing = n != 0;
}

unsigned ss_modes_objects(float out[64][3])
{
    if (!active || expired || finished) return 0;
    pthread_mutex_lock(&scene_lock);
    unsigned n = nvisible;
    memcpy(out, visible, n * sizeof visible[0]);
    pthread_mutex_unlock(&scene_lock);
    return n;
}

/* PC DICT has Deadline and Onslaught only in English, French and German.
 * Survival Race already has all seven translations.
 * The port selects one language per process (GameLanguage.java). */
void ss_modes_text(void (*lifted)(void))
{
    uint32_t arg = MEM32(g_esp + 4);
    lifted();
    if (!arg || !ss_modes_enabled()) return;
    const char *key = (const char *)GPTR(arg);
    /* The HUD resolves these before expanding the colour and button tokens
     * in 005621B0. Keep the helicopter icon and replace only the touch hint. */
    if (onslaught_active && (!strcasecmp(key, "TEXT_TRIGGER_BLUE_DEFLECTION") ||
                             !strcasecmp(key, "TEXT_DEFLECT_L2_CHOPPER_MISSILES"))) {
        if (ss_pad_source_get() != SS_PROMPT_TOUCH || (ss_split_state() & 1) || !ons_playing()) return;
        const char *lang = getenv("SS_GAME_LANGUAGE");
        if (!lang || (strcmp(lang, "1") && strcmp(lang, "6"))) return;
        static const char *const prompts[2][2] = {
            { "*BLUE_HC* TAP THE BAR UNDER YOUR CAR TO DEFLECT MISSILES",
              "*RED_HC* TAP THE BAR UNDER YOUR CAR TO DEFLECT MISSILES" },
            { "*BLUE_HC* ДЛЯ ОТРАЖЕНИЯ РАКЕТ КОСНИТЕСЬ ШКАЛЫ ПОД МАШИНОЙ",
              "*RED_HC* ДЛЯ ОТРАЖЕНИЯ РАКЕТ КОСНИТЕСЬ ШКАЛЫ ПОД МАШИНОЙ" },
        };
        static uint32_t guest[2][2];
        unsigned ru = *lang == '6', red = !strcasecmp(key, "TEXT_DEFLECT_L2_CHOPPER_MISSILES");
        if (!guest[ru][red]) guest[ru][red] = void_gstrdup(prompts[ru][red]);
        if (guest[ru][red]) g_eax = guest[ru][red];
        return;
    }
    static const char *const prefix[] = { "TEXT_GAMEMODE_TimeTrialPlus_HELP_LINE",
                                          "TEXT_GAMEMODE_KingOfTheAir_HELP_LINE" };
    unsigned mode = 0;
    unsigned line;
    if (!strcasecmp(key, "TEXT_GAMEMODE_NAME_TimeTrialPlus")) line = 0;
    else if (!strcasecmp(key, "TEXT_GAMEMODE_NAME_KingOfTheAir")) { mode = 1; line = 0; }
    else {
        while (mode < 2 && strncasecmp(key, prefix[mode], strlen(prefix[mode]))) ++mode;
        if (mode == 2) return;
        const char *digit = key + strlen(prefix[mode]);
        if (*digit < '1' || *digit > '5' || digit[1]) return;
        line = *digit - '0';
    }
    static const char *const air[8][6] = {
        [3] = { "ASSALTO", "PORTATI IN TESTA AL GRUPPO", "GUADAGNI PUNTI DOPO OGNI SALVA",
                "PIÙ SEI AVANTI, PIÙ PUNTI OTTIENI", "L'ELICOTTERO SPARA MISSILI A CHI È IN TESTA",
                "LA GARA TERMINA DOPO 20 SALVE" },
        [5] = { "ASALTO", "PONTE EN CABEZA", "SUMAS PUNTOS TRAS CADA OLEADA",
                "CUANTO MÁS ADELANTE ESTÉS, MÁS PUNTOS GANARÁS", "EL HELICÓPTERO DISPARA MISILES AL LÍDER",
                "LA CARRERA TERMINA TRAS 20 OLEADAS" },
        [6] = { "НАТИСК", "ВЫРВИСЬ ВПЕРЁД", "ПОСЛЕ КАЖДОГО ЗАЛПА НАЧИСЛЯЮТСЯ ОЧКИ",
                "ЧЕМ ВЫШЕ ПОЗИЦИЯ, ТЕМ БОЛЬШЕ ОЧКОВ", "ВЕРТОЛЁТ ВЫПУСКАЕТ РАКЕТЫ ПО ЛИДЕРУ",
                "ГОНКА ЗАКОНЧИТСЯ ПОСЛЕ 20 ЗАЛПОВ" },
        [7] = { "NATARCIE", "WYJDŹ NA PROWADZENIE", "PO KAŻDEJ SALWIE ZDOBYWASZ PUNKTY",
                "IM WYŻSZA POZYCJA, TYM WIĘCEJ PUNKTÓW", "ŚMIGŁOWIEC STRZELA RAKIETAMI DO LIDERA",
                "WYŚCIG KOŃCZY SIĘ PO 20 SALWACH" },
    };
    static const char *const text[8][6] = {
        [3] = { "TEMPO LIMITE", "COMPLETA UN GIRO PRIMA CHE SCADA IL TEMPO",
                "RACCOGLI GLI OROLOGI IN DERAPATA PER FERMARE IL TEMPO PER 2 S",
                "SENZA DERAPATA IL TEMPO SI FERMA SOLO PER 0,5 S",
                "I POWER PLAY SI ATTIVANO AUTOMATICAMENTE DAVANTI A TE", " " },
        [5] = { "CONTRARRELOJ", "COMPLETA UNA VUELTA ANTES DE QUE SE ACABE EL TIEMPO",
                "RECOGE RELOJES DERRAPANDO PARA PARAR EL CRONO 2 S",
                "SIN DERRAPAR EL CRONO SOLO SE PARA 0,5 S",
                "LOS POWER PLAYS SE ACTIVAN AUTOMÁTICAMENTE DELANTE DE TI", " " },
        [6] = { "ДЕДЛАЙН", "ЗАВЕРШИ КРУГ ДО ИСТЕЧЕНИЯ ВРЕМЕНИ",
                "СОБИРАЙ ЧАСЫ В ЗАНОСЕ, ЧТОБЫ ОСТАНОВИТЬ ТАЙМЕР НА 2 С",
                "БЕЗ ЗАНОСА ТАЙМЕР ОСТАНОВИТСЯ ЛИШЬ НА 0,5 С",
                "ЛОВУШКИ ВПЕРЕДИ СРАБАТЫВАЮТ АВТОМАТИЧЕСКИ", " " },
        [7] = { "LIMIT CZASU", "UKOŃCZ OKRĄŻENIE, ZANIM UPŁYNIE CZAS",
                "ZBIERAJ ZEGARY W POŚLIZGU, ABY ZATRZYMAĆ CZAS NA 2 S",
                "BEZ POŚLIZGU CZAS ZATRZYMA SIĘ TYLKO NA 0,5 S",
                "PUŁAPKI PRZED TOBĄ URUCHAMIAJĄ SIĘ AUTOMATYCZNIE", " " },
    };
    const char *lang = getenv("SS_GAME_LANGUAGE");
    unsigned id = lang && *lang >= '1' && *lang <= '7' ? *lang - '0' : 0;
    const char *label = mode ? air[id][line] : text[id][line];
    if (!label) return;
    static uint32_t strings[2][6];
    if (!strings[mode][line]) strings[mode][line] = void_gstrdup(label);
    if (strings[mode][line]) g_eax = strings[mode][line];
}

static int named(uint32_t p, const char *name)
{
    return p && !strcasecmp((const char *)GPTR(p), name);
}

static int local_setup(uint32_t setup)
{
    /* PC network race contexts are 6 and 7 (the same check as the native
     * synchronized grid sequence). Never activate an add-on from LAN setup. */
    if (MEM32(setup) == 6 || MEM32(setup) == 7) return 0;
    uint32_t world = read_ptr(0xd5a1c8), context = read_ptr(world + 0x14);
    return !context || (MEM32(context) != 6 && MEM32(context) != 7);
}

void ss_modes_menu(void (*lifted)(void))
{
    uint32_t rows = MEM32(g_esp + 4), play = MEM32(g_esp + 8);
    lifted();
    if (!ss_modes_enabled()) return;
    if (!read_ptr(0xd5a1c8)) {
        pickup_sound(-1); /* preload while still in the menu */
        modes_effects_menu();
    }
    /* 77A980 builds a vector of {mode, solo ordinal, locked}. There is no
     * season episode to unlock a DLC-only row. Leave every other flag alone. */
    for (uint32_t i = 0; i < MEM32(rows + 4); ++i) {
        uint32_t row = MEM32(rows + 8) + 12 * i;
        if (!MEM32(row)) continue;
        uint32_t name = MEM32(MEM32(row) + 12);
        if (!play && named(name, "TimeTrialPlus")) {
            MEM8(row + 8) = 0;
            void_log("[modes] Quick Play Deadline row %u of %u", i, MEM32(rows + 4));
        } else if (play == 2 && named(name, "NemesisRace")) {
            /* 77AA5F only assigns movie ordinals for rows present in solo. */
            MEM32(row + 4) = 25;
            MEM8(row + 8) = 0;
            void_log("[modes] split Survival Race row %u of %u", i, MEM32(rows + 4));
        } else if ((play == 0 || play == 2) && named(name, "KingOfTheAir")) {
            MEM32(row + 4) = 26;
            MEM8(row + 8) = 0;
            void_log("[modes] local Onslaught row %u of %u play %u", i, MEM32(rows + 4), play);
        }
    }
}

void ss_modes_tracks(void (*lifted)(void))
{
    uint32_t rows = MEM32(g_esp + 4), play = MEM32(g_esp + 8);
    uint32_t mode = MEM32(g_esp + 12);
    int deadline = ss_modes_enabled() && play == 0 && named(mode, "TimeTrialPlus");
    int trucks = ss_modes_enabled() && play == 2 && named(mode, "NemesisRace");
    int air = ss_modes_enabled() && (play == 0 || play == 2) && named(mode, "KingOfTheAir");
    lifted();
    /* 77AC40 looks for a matching season event before unlocking a course.
     * Deadline has no season events. The local playlist has already filtered
     * out absent/unsupported routes, including an uninstalled Quarry. */
    if (!deadline && !trucks && !air) return;
    uint32_t n = read_ptr(rows + 4), data = read_ptr(rows + 8);
    if (n > (air ? 9 : trucks ? 5 : 12) || !data || !void_vm_readable(data, n * 8)) return;
    for (unsigned i = 0; i < n; ++i) MEM8(data + 8*i + 4) = 0;
    void_log("[modes] local %s courses %u unlocked", air ? "Onslaught" : trucks ? "Survival Race" : "Deadline", n);
}

/* Movie IDs 6..22 are tracks, 23 is Locked. Remap at the event-only
 * accessor, before the track/movie dispatch, to avoid replacing track 0. */
void ss_modes_movie_id(void (*lifted)(void))
{
    lifted();
    if (ss_modes_enabled() && g_eax == 6) g_eax = 24;
}

void ss_modes_movie(void (*lifted)(void))
{
    uint32_t id = MEM32(g_esp + 4);
    lifted();
    if (ss_modes_enabled() && (id == 24 || id == 25 || id == 26)) {
        static uint32_t movie[3];
        unsigned i = id - 24;
        if (!movie[i]) movie[i] = void_gstrdup(i == 2 ? "data|Movies/Screens/QuickPlay/FE_Onslaught.bik" :
                                        i == 1 ? "data|Movies/Screens/QuickPlay/FE_Survival_Race.bik" :
                                                 "data|Movies/Screens/QuickPlay/FE_Deadline.bik");
        g_eax = movie[i];
    }
}

void ss_modes_select(void (*lifted)(void))
{
    uint32_t setup = g_ecx;
    lifted();
    if (!ss_modes_enabled() || setup != 0xd62108) return;
    uint32_t mode = MEM32(setup + 0x988);
    int deadline = local_setup(setup) && named(mode, "TimeTrialPlus.params");
    int trucks = local_setup(setup) && named(mode, "NemesisRace.params");
    int air = local_setup(setup) && named(mode, "KingOfTheAir.params");
    if (deadline != active || trucks != survival || air != onslaught_active)
        void_log("[modes] select %s", mode ? (const char *)GPTR(mode) : "");
    if (deadline != active) expired = 0;
    active = deadline;
    survival = trucks;
    if (air != onslaught_active) {
        ons_ready = 0;
        memset(ons_dials, 0, sizeof ons_dials);
    }
    onslaught_active = air;
    if (!active) ss_modes_drawing = 0;
}

static uint32_t route_hash(uint32_t key, const char *s)
{
    for (; *s; ++s) {
        unsigned char c = *s;
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        key = key * 31 + c;
    }
    return key;
}

static const char *text_at(uint32_t p);
void ss_modes_start(void (*lifted)(void))
{
    uint32_t self = g_ecx;
    lifted();
    const uint32_t setup = 0xd62108;
    void_log("[modes] start mode=%.40s track=%.40s", text_at(read_ptr(setup + 0x988)), text_at(setup + 0xe0));
    if (!ss_modes_enabled()) return;
    active = local_setup(setup) && named(MEM32(setup + 0x988), "TimeTrialPlus.params");
    survival = local_setup(setup) && named(MEM32(setup + 0x988), "NemesisRace.params");
    uint32_t audio_car = read_ptr(self + 0x30);
    if (audio_car && !MEM32(audio_car + 0x118)) modes_effects_reset();
    if (!active) return;
    const char *track = (const char *)GPTR(setup + 0xe0);
    uint32_t sub = MEM32(setup + 0x1e0);
    const char *variant = sub ? (const char *)GPTR(sub) : "";
    uint32_t hash = route_hash(route_hash(route_hash(0, track), "/"), variant);
    route = hash;
    limit = ss_modes_route(hash, points, &count, &normal_bonus, &drift_bonus);
    collected = 0;
    previous_position_valid = 0;
    freeze = notice = 0;
    elapsed = 0;
    finished = 0;
    ss_modes_drawing = 0;
    memset(scores, 0, sizeof scores);
    pthread_mutex_lock(&scene_lock);
    nvisible = 0;
    pthread_mutex_unlock(&scene_lock);
    uint32_t car = MEM32(self + 0x30);
    if (car && !MEM32(car + 0x118))
        void_log("[modes] start %s/%s limit %.0f enabled %d end %d", track, variant,
                 limit, MEM8(0xd5f2e4), MEM8(0xd5ef56));
    if (limit <= 0) { active = 0; return; }
    uint32_t output = MEM32(self + 0x2c);
    MEMF(output + 8) = MEMF(output + 12) = limit;
    expired = 0;
    last_second = -1;
}

void ss_modes_tick(void (*lifted)(void))
{
    uint32_t self = g_ecx;
    /* 4454F8 subtracts the simulation step, 4457EA clamps at zero, and
     * ret 4 pops the argument. Near expiry the change in the displayed
     * timer can be much smaller than the time spent in this tick. */
    float step = active ? MEMF(g_esp + 4) : 0;
    lifted();
    if (!active) return;
    uint32_t output = MEM32(self + 0x2c);
    MEMF(output + 8) = limit;
    if (MEM32(MEM32(self + 0x30) + 0x118)) return; /* seven dummy targets */
    float left = MEMF(output + 12), previous = MEMF(output + 16);
    /* The guest leaves the timer unchanged outside active racing, even
     * when the caller supplied a positive step. A pause consumes no bonus. */
    if (expired || !MEM8(output + 4) || !(previous > left && step > 0 && step < 1)) return;
    elapsed += step;
    pickups();
    if (freeze > 0) {
        float held = fminf(freeze, step);
        freeze -= held;
        left = fmaxf(0, previous - (step - held));
        MEMF(output + 12) = left;
    }
    if (left <= 0) { expired = 1; ss_modes_drawing = 0; }
    int second = (int)left + (left > (int)left);
    if (second != last_second && (second % 10 == 0 || second < 4)) {
        void_log("[modes] countdown %.3f", left);
        last_second = second;
    }
}

/* 4C51C0 calls 7CBCE0 to choose the countdown branch (TEXT_COUNTDOWN)
 * instead of the increasing lap clock. Only this HUD call uses the getter. */
void ss_modes_hud(void (*lifted)(void))
{
    lifted();
    if (onslaught_active) ons_hud(MEM32(g_esp + 0x1c));
    modes_effects_tick();
    if (!active) return;
    g_eax |= 1;
    if (notice <= 0 || expired || finished) return;
    /* 4C5208 reads the HUD from ESP+1C. Reuse 55C820's addTimeV2
     * widget with the fractional seconds that its integer format loses. */
    uint32_t hud = MEM32(g_esp + 0x1c);
    uint32_t timer = read_ptr(read_ptr(hud + 0x134) + 0x20);
    if (!timer || !read_ptr(timer + 0x14)) return;
    static uint32_t text, result;
    if (!text) text = void_galloc(32);
    if (!result) result = void_galloc(32);
    if (!text || !result) return;
    pickup_sound(drift_notice);
    snprintf((char *)GPTR(text), 32, "+%.1f", notice);
    const uint32_t args[] = { result, 4, 0, 0xbb057c, 0, 4, 0, text, 0 };
    uint32_t eax = g_eax, ecx = g_ecx, edx = g_edx;
    void_call_guest_this(0x4de5e0, timer + 0x1b0, 9, args);
    g_eax = eax; g_ecx = ecx; g_edx = edx;
    void_log("[modes] addTimeV2 %.2f", notice);
    notice = 0;
}

/* PC lacks this mapping in both the C1FE30 and C1F3E0 tables, though
 * EventObjectives and RaceResults already have the authored GFX frame. */
static uint32_t deadline_frame(void)
{
    static uint32_t token[3];
    unsigned index = onslaught_active ? 2 : survival ? 1 : 0;
    if (!token[index]) token[index] = void_gstrdup(index == 2 ? "KOA" : index == 1 ? "survivalRace" : "timeTrialPlus");
    return token[index];
}

static const char *text_at(uint32_t p)
{
    return p && void_vm_readable(p, 48) ? (const char *)GPTR(p) : "";
}

/* 004DD2E0 names the frame of an event's icon: this = a pointer to the event, result = a string object. The log tells
 * whether an icon that a player calls wrong was chosen wrong or drawn wrong. */
void ss_modes_label(void (*lifted)(void))
{
    static uint32_t last[8];
    static unsigned next;
    uint32_t event = read_ptr(g_ecx), kind = read_ptr(event + 0xe4), mode = read_ptr(event);
    lifted();
    const char *label = text_at(read_ptr(g_eax));
    uint32_t key = route_hash(route_hash(kind + 1, text_at(mode)), label);
    for (unsigned i = 0; i < 8; ++i) if (last[i] == key) return;
    last[next++ % 8] = key;
    void_log("[modes] icon type=%u mode=%.40s label=%.40s", kind, text_at(mode), label);
}

void ss_modes_objective(void)
{
    if (!active && !survival && !onslaught_active) return;
    uint32_t token = deadline_frame();
    if (token) g_ebx = token;
}

void ss_modes_icon(void)
{
    /* 8033F3 passes the mode frame to RaceResults.SetStaticData. */
    if (!active && !survival && !onslaught_active) return;
    uint32_t token = deadline_frame();
    if (token) g_ecx = token;
}

void ss_modes_finish(void)
{
    /* RaceEnd reads a separate DNF flag into AL before ShowPosition. */
    if (!active) return;
    if (expired) g_eax |= 1;
    else if (g_esi && void_vm_readable(g_esi + 0x39c, 4))
        MEM32(g_esi + 0x39c) = 0; /* solo completion has no competing target */
    ss_modes_drawing = 0;
    if (atomic_exchange(&finished, 1) || expired || (g_eax & 255) || elapsed <= 0 || elapsed > 3600) return;
    /* Keep Deadline records outside both the save and the PC leaderboard.
     * Replace only after a complete write. A timeout/retry never writes. */
    char path[1152], tmp[1180];
    snprintf(path, sizeof path, "%s/deadline-%08x.ms", void_data_dir(), route);
    snprintf(tmp, sizeof tmp, "%s.tmp-XXXXXX", path);
    unsigned ms = (unsigned)llround(elapsed * 1000), best = 0;
    FILE *f = fopen(path, "r");
    if (f) { if (fscanf(f, "%u", &best) != 1) best = 0; fclose(f); }
    void_log("[modes] finish route %08x elapsed %u ms previous %u", route, ms, best);
    if (best && best <= ms) return;
    int fd = mkstemp(tmp);
    if (fd < 0) return;
    int ok = dprintf(fd, "%u\n", ms) > 0 && !fsync(fd);
    if (close(fd) || !ok || rename(tmp, path)) unlink(tmp);
    else void_log("[modes] new best %08x %u ms", route, ms);
}

/* Own interpretation: Deadline is a solo completion/time event. PC Time
 * Trial's seven synthetic target times have no source in Deadline's readable
 * rules, help or route overrides. Present the actual player's result only.
 * Restore source presence flags after building the UI's separate row vector. */
void ss_modes_results(void (*lifted)(void))
{
    uint32_t source[8];
    uint8_t present[8];
    int solo = active;
    if (solo) {
        for (unsigned i = 0; i < 8; ++i) {
            uint32_t row = g_ecx + 0x2f8 + 0x3c * i;
            source[i] = row;
            present[i] = MEM8(row + 0x29);
            if (!MEM8(row + 0x28)) MEM8(row + 0x29) = 0;
            else if (present[i] && read_ptr(row + 0x34)) MEM32(MEM32(row + 0x34) + 0x10) = 0;
        }
    }
    lifted();
    if (solo) {
        for (unsigned i = 0; i < 8; ++i) MEM8(source[i] + 0x29) = present[i];
        void_log("[modes] solo Deadline results, no Time Trial targets");
    }
}

void ss_modes_dnf(void)
{
    /* 8026E7 chooses TEXT_DNF when CL is nonzero. */
    if (active && expired && MEM8(g_edi + 0x28)) g_ecx |= 1;
}

/* The supplied TruckSurvivalRace requests Player rank 0. Race's distance
 * ranking supplies that rank; retain the native backward-progress/range
 * eligibility checks. Trace actual target choices, not a presumed barrel hit. */
void ss_modes_target(void (*lifted)(void))
{
    uint32_t self = g_ecx, input = MEM32(g_esp + 8);
    uint32_t params = ons_playing() ? read_ptr(read_ptr(self + 4) + 0x1a0) : 0;
    uint32_t selection = params ? MEM32(params + 0x27cc) : 0;
    /* PC does not parse Highest Distance Raced. Use its rank selector with
     * the mode-scoped distance override, retaining native target eligibility. */
    if (params) MEM32(params + 0x27cc) = 0;
    lifted();
    if (params) MEM32(params + 0x27cc) = selection;
    if (!survival) return;
    uint32_t target = read_ptr(self + 0x5c);
    if (target >= 8 || !input || !void_vm_readable(input, 0xc04) || target >= MEM32(input + 0xc00)) return;
    static struct { uint32_t self, target, rank; } actors[8];
    uint32_t rank = MEM32(input + target * 0x168 + 0x24);
    for (unsigned i = 0; i < 8; ++i) {
        if (actors[i].self && actors[i].self != self) continue;
        if (actors[i].self != self || actors[i].target != target || actors[i].rank != rank) {
            actors[i].self = self; actors[i].target = target; actors[i].rank = rank;
            void_log("[modes] Survival Race truck %08x target driver %u distance rank %u", self, target, rank);
        }
        break;
    }
}
