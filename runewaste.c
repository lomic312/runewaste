/*
 * RUNEWASTE v2.1.2 - fantasy survival roguelike in the spirit of Cataclysm: DDA
 * C99 + x86-64 inline assembly (with portable fallbacks).
 * ASCII map and art; Russian UTF-8 interface. No external libraries.
 *
 * Build:  gcc -O2 -o runewaste runewaste.c
 * Run:    ./runewaste [seed]        (Linux/macOS; 80x24 recommended)
 *         Esc opens the menu; the viewport follows terminal resizing.
 *
 * v1.1.0: movement on the numpad (7/8/9, 4/5/6, 1/2/3), all other actions
 * under the left hand, and a character sheet with an ASCII race portrait.
 * v2.0.0: childhood and hidden lifespan, accelerated time, accessible towns,
 * configurable side-panel hints and a larger life-event content pack.
 * v2.1.0: clean racial portraits, a paginated family tree in the Esc menu,
 * random parental/family fates and caregiving, and restricted infant years.
 * v2.1.1: born at home instead of the world map; town gates open at any age;
 * the world map stays closed until age 3.
 * v2.1.2: real-time clock — an hour of real life is a year of the hero;
 * actions cost no time and monsters answer every action separately.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <ctype.h>
#include <unistd.h>
#include <termios.h>
#include <time.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <errno.h>

typedef uint8_t u8; typedef uint32_t u32; typedef uint64_t u64;

#define GAME_VERSION "2.2.0"

#define TICKS_PER_HOUR 60
#define CHILDHOOD_AGE 16
#define INFANT_AGE 3

#define MW 160
#define MH 80
#define MAXE 96
#define MAXS 48
#define FAM_MAX 32
#define FOODMAX 1000
#define WATERMAX 800
#define ENMAX 1000

/* ================= ASSEMBLY LAYER ================= */
/* rotate-left used by the xoroshiro128+ generator */
static inline u64 rotl64(u64 x, int k) {
#if defined(__x86_64__) && defined(__GNUC__)
    __asm__("rolq %%cl, %0" : "+r"(x) : "c"(k) : "cc");
    return x;
#else
    return (x << k) | (x >> (64 - k));
#endif
}
/* CPU time-stamp counter: seed entropy */
static inline u64 cpu_ticks(void) {
#if defined(__x86_64__) && defined(__GNUC__)
    u32 lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((u64)hi << 32) | lo;
#else
    return (u64)clock();
#endif
}
/* block fill (rep stosb): clears maps and FOV buffers every turn */
static inline void fast_fill(void *dst, int v, size_t n) {
#if defined(__x86_64__) && defined(__GNUC__)
    __asm__ volatile("rep stosb" : "+D"(dst), "+c"(n) : "a"(v) : "memory");
#else
    memset(dst, v, n);
#endif
}

/* ================= RNG + NOISE ================= */
static u64 rs[2];
static u64 splitmix(u64 *s) {
    u64 z = (*s += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}
static void seed_rng(u64 s) { rs[0] = splitmix(&s); rs[1] = splitmix(&s); }
static u64 rnd64(void) {
    u64 s0 = rs[0], s1 = rs[1], r = s0 + s1;
    s1 ^= s0;
    rs[0] = rotl64(s0, 24) ^ s1 ^ (s1 << 16);
    rs[1] = rotl64(s1, 37);
    return r;
}
static int rnd(int n) { return n <= 0 ? 0 : (int)((rnd64() >> 33) % (u64)n); }
static int range(int a, int b) { return a + rnd(b - a + 1); }
static int pct(int p) { return rnd(100) < p; }
static int dice(int n, int s) { int t = 0; while (n-- > 0) t += 1 + rnd(s); return t; }
static int imax(int a, int b) { return a > b ? a : b; }
static int imin(int a, int b) { return a < b ? a : b; }
static int sgn(int a) { return (a > 0) - (a < 0); }
static int cheb(int a, int b, int c, int d) { int x = abs(a - c), y = abs(b - d); return x > y ? x : y; }

static float nz(int x, int y, u32 s) {
    u32 h = (u32)x * 374761393u + (u32)y * 668265263u + s * 2246822519u;
    h = (h ^ (h >> 13)) * 1274126177u; h ^= h >> 16;
    return (h & 0xFFFF) / 65535.0f;
}
static float smt(float t) { return t * t * (3 - 2 * t); }
static float vn(float x, float y, u32 s) {
    int xi = (int)x, yi = (int)y; float fx = smt(x - xi), fy = smt(y - yi);
    float a = nz(xi, yi, s), b = nz(xi + 1, yi, s), c = nz(xi, yi + 1, s), d = nz(xi + 1, yi + 1, s);
    return a + (b - a) * fx + (c - a) * fy + (a - b - c + d) * fx * fy;
}
static float fbm(float x, float y, u32 s) {
    float v = 0, a = 1, t = 0;
    for (int i = 0; i < 4; i++) { v += vn(x, y, s + i * 77) * a; t += a; a *= .5f; x *= 2; y *= 2; }
    return v / t;
}

/* ================= DATA TABLES ================= */
typedef struct { char ch; u8 col, pass, opaque; int cost; const char *name; } TInfo;
enum { T_WATER, T_PLAIN, T_FOREST, T_HILL, T_MOUNT, T_SWAMP, T_DESERT, T_SNOW,
       T_WALL, T_FLOOR, T_DOOR, T_UP, T_DOWN, T_CHEST, T_GRASS, T_TREE, T_ROCK,
       T_WELL, T_SAND, T_SNOWG, T_BONES, T_SHRINE, T_TREE_PASS,
       T_BED, T_TABLE, T_SHELF, T_COUNT };
static const TInfo TI[T_COUNT] = {
    {'~',34,0,0,0,"глубокая вода"}, {'.',32,1,0,10,"равнина"}, {'T',92,1,0,12,"лес"},
    {'n',33,1,0,14,"холмы"}, {'^',97,1,1,25,"горы"}, {'"',36,1,0,14,"болото"},
    {':',93,1,0,12,"пустыня"}, {'*',97,1,0,14,"снежное поле"},
    {'#',37,0,1,1,"стена"}, {'.',37,1,0,1,"пол"}, {'+',33,1,0,1,"дверь"},
    {'<',97,1,0,1,"лестница вверх"}, {'>',97,1,0,1,"лестница вниз"}, {'$',93,1,0,1,"сундук"},
    {'"',32,1,0,1,"трава"}, {'T',32,0,0,1,"дерево"}, {'o',37,0,0,1,"валун"},
    {'O',96,0,0,1,"колодец"}, {':',93,1,0,1,"песок"}, {',',97,1,0,1,"снег"}, {'%',37,1,0,1,"кости"},
    {'+',93,1,0,1,"алтарь"}, {'T',32,1,0,1,"дерево"},
    {'=',36,0,0,1,"кровать"}, {'_',37,0,0,1,"стол"}, {'[',33,0,0,1,"полка"}
};

enum { ST_STR, ST_DEX, ST_CON, ST_INT, ST_WIS, ST_CHA };
static const char *STN[6] = {"СИЛ","ЛОВ","ТЕЛ","ИНТ","МДР","ХАР"};
enum { SK_MELEE, SK_ARCH, SK_SURV, SK_MAGIC, SK_MED, SK_STEALTH, SK_SPEECH, SK_CRAFT, NSK };
static const char *SKN[NSK] = {"Ближний бой","Стрельба","Выживание","Магия","Медицина","Скрытность","Речь","Ремесло"};
enum { PATH_SCHOOL, PATH_BOOKS, PATH_TRAIN };
static const char *PATHN[] = {"Школа", "Книги", "Тренировки"};

static const struct { const char *n; int m[6]; int hp, mp; } RACE[] = {
    {"Человек",{ 0, 0, 0, 0, 0, 1}, 0, 0}, {"Эльф",   {-1, 2,-1, 1, 1, 0},-2, 4},
    {"Дварф",  { 1,-1, 2, 0, 0,-1}, 4, 0}, {"Полурослик",{-2, 2, 0, 0, 1, 1}, 0, 0},
    {"Полуорк",{ 2, 0, 1,-1, 0,-1}, 3, 0}, {"Тифлинг",{ 0, 0,-1, 2, 0, 1}, 0, 3}
};
static const char *RACE_D[] = {
    "выносливый и разносторонний, умеет говорить с людьми",
    "ловкий и мудрый, с даром к магии, но хрупкий",
    "крепкий и терпеливый, мастер ремесла и камня",
    "малый, проворный и удачливый, любит тихие тропы",
    "сильный и живучий, с тяжёлой рукой и добрым сердцем",
    "с рогами и хвостом, кровь его помнит древнюю магию"
};
/* A small racial longevity bias; the exact number remains hidden. */
static const int RACE_LIFE[6] = {0, 12, 6, 0, 4, 8};
/* Clean terminal line art for the six races.
 * Every row uses the same 32-column canvas; no image files are needed. */
#define PORTRAIT_COLS 32
#define PORTRAIT_ROWS 14
static const char *PORTRAIT[6][PORTRAIT_ROWS] = {
    { /* Человек */
        "            .--------.",
        "          .'  .----.  '.",
        "         /   /      \\   \\",
        "        |   |  o  o  |   |",
        "        |   |   __   |   |",
        "         \\   \\  '--' /  /",
        "          '.  '----'  .'",
        "            |        |",
        "           /|        |\\",
        "          / |________| \\",
        "         /__|        |__\\",
        "            /        \\",
        "           /          \\",
        "          /____________\\" },
    { /* Эльф */
        "            .--------.",
        "          .'  ~~~~~~  '.",
        "         /   /      \\   \\",
        "        <   |  o  o  |   >",
        "        <   |   __   |   >",
        "         \\   \\  '--' /  /",
        "          '.  '----'  .'",
        "            |        |",
        "           /|        |\\",
        "          / |  /\\    | \\",
        "         /__| /  \\   |__\\",
        "            /  \\  /  \\",
        "           /    \\/    \\",
        "          /____________\\" },
    { /* Дварф */
        "           .--------.",
        "         .'  .----.  '.",
        "        /   /------\\   \\",
        "       |   |  o  o  |   |",
        "       |   |   __   |   |",
        "        \\   \\ /----\\  /",
        "         '.  |====|  .'",
        "           |  |====|  |",
        "          /|  |====|  |\\",
        "         / |__|====|__| \\",
        "        /__|  |====|  |__\\",
        "           /   |====|   \\",
        "          /    |====|    \\",
        "         /_____|====|_____\\" },
    { /* Полурослик */
        "              .------.",
        "            .'  (())  '.",
        "           /   /    \\   \\",
        "          <   | o  o |   >",
        "          <   |  __  |   >",
        "           \\   \\ '--' /  /",
        "            '.  '----' .'",
        "              |      |",
        "             /|      |\\",
        "            / |______| \\",
        "           /__|      |__\\",
        "              /      \\",
        "             /  [==]  \\",
        "            /__________\\" },
    { /* Полуорк */
        "           .--------.",
        "         .'  .----.  '.",
        "        /   /------\\   \\",
        "       <   |  o  o  |   >",
        "       <   |  /\\/\\   |   >",
        "        \\   \\ \\__/  /  /",
        "         '.  /V  V\\  .'",
        "           |  /\\/\\  |",
        "          /|  |====|  |\\",
        "         / |__|====|__| \\",
        "        /__|  |====|  |__\\",
        "           /   |====|   \\",
        "          /    |====|    \\",
        "         /_____|====|_____\\" },
    { /* Тифлинг */
        "           /\\          /\\",
        "          /  \\________/  \\",
        "         /   /      \\   \\",
        "        <   |  o  o  |   >",
        "        <   |   __   |   >",
        "         \\   \\  '--' /  /",
        "          '.  '----'  .'",
        "            |        |",
        "           /|        |\\",
        "          / |________| \\",
        "         /__|        |__\\",
        "            /        \\",
        "           /  ~    ~  \\",
        "          /____\\__/____\\" },
};

static const struct { const char *n; int s[6]; const char *d; } ORG[] = {
    {"Батрак",{SK_SURV,2,SK_MELEE,1,SK_CRAFT,1},"работали на ферме, пока не пришла чума"},
    {"Изгнанный дворянин",{SK_SPEECH,2,SK_MELEE,1,SK_ARCH,1},"лишились титула после предательства родных"},
    {"Дезертир",{SK_MELEE,2,SK_SURV,1,SK_STEALTH,1},"бежали с проигранной войны с краденым клинком"},
    {"Ученик лекаря",{SK_MED,2,SK_SURV,1,SK_CRAFT,1},"толкли травы в городе, охваченном чумой"},
    {"Отчисленный маг",{SK_MAGIC,2,SK_SPEECH,1,SK_CRAFT,1},"были изгнаны из академии за запретные книги"},
    {"Контрабандист",{SK_STEALTH,2,SK_SPEECH,1,SK_ARCH,1},"провозили контрабанду через перевалы"},
    {"Сирота храма",{SK_MED,1,SK_MAGIC,1,SK_SURV,1},"выросли у молчаливых монахов мертвого бога"},
    {"Браконьер",{SK_ARCH,2,SK_SURV,1,SK_STEALTH,1},"охотились в лесах лорда и ни разу не попались"},
    {"Ученик кузнеца",{SK_CRAFT,2,SK_MELEE,1,SK_SURV,1},"ковали оружие для гарнизона, пока тот не пал"},
    {"Странствующий студент",{SK_MAGIC,1,SK_SPEECH,1,SK_SURV,1},"искали знания в заброшенных библиотеках"}
};
enum { TR_KEEN, TR_IRON, TR_QUICK, TR_ARCANE, TR_LUCKY, TR_THICK, TR_ENDURANCE, TR_HERB, TR_FAST, TR_SILVER, TR_SURV, TR_LONG_LIFE,
       TR_FRAIL, TR_GLUT, TR_FATIGUE, TR_CLUMSY, TR_COWARD, TR_SICK, TR_NEAR, TR_CURSE, TR_DRY, TR_SHORT_LIFE, NTR };
static const struct { const char *n; int good; const char *d; } TRT[NTR] = {
    {"Острый глаз",1,"видите дальше"}, {"Железный желудок",1,"голод растет медленно"}, {"Проворство",1,"+2 ЛОВ"},
    {"Магическая кровь",1,"+6 маны"}, {"Удача",1,"иногда судьба отводит удар"}, {"Толстая кожа",1,"+1 к броне"},
    {"Выносливость",1,"медленнее теряете силы"}, {"Травник",1,"лучше находите ресурсы"}, {"Быстрое лечение",1,"быстрее восстанавливаетесь"},
    {"Красноречие",1,"цены ниже"}, {"Выживший в чуме",1,"сопротивление болезням"},
    {"Долгая жизнь",1,"судьба благосклоннее к вам"},
    {"Хрупкость",0,"-8 к макс. здоровью"}, {"Обжорство",0,"голод растет быстро"}, {"Неравный ритм",0,"быстрее теряете силы"},
    {"Неуклюжесть",0,"-2 ЛОВ"}, {"Трусость",0,"слабы при ранении"}, {"Болезненность",0,"легко подхватываете болезни"},
    {"Близорукость",0,"видите хуже вдаль"}, {"Проклятие",0,"неудачи преследуют вас"}, {"Сухое горло",0,"жажда растет быстро"},
    {"Короткая нить",0,"судьба обрывается раньше"}
};
enum { D_FEVER, D_LUNG, D_ROT, D_MOON, D_WASTE, D_SHAKE, ND };
static const struct { const char *n, *d; } DIS[ND] = {
    {"Болотная лихорадка","постепенный урон от жара"}, {"Серое легкое","быстрее устаете"},
    {"Кровавая гниль","нет естественного лечения"}, {"Лунное безумие","случайно спотыкаетесь"},
    {"Истощение","голод растет вдвое быстрее"}, {"Дрожь","-3 к попаданию"}
};
enum { A_FIRE, A_HEAL, A_SHADOW, A_BERSERK, A_NOVA, A_DRAIN, A_WARD, A_FEAR, A_MEND, NAB };
static const struct { const char *n; int cost; const char *d; } AB[NAB] = {
    {"Огненная стрела",5,"2к6+ИНТ+Магия урона, дальность 7"}, {"Целебный свет",6,"лечит 2к6+МДР+Магия"},
    {"Теневой шаг",4,"скачок до 5 клеток"}, {"Ярость",3,"+3 к ближнему урону на 25 ходов"},
    {"Ледяная волна",6,"1к8+ИНТ всем соседним врагам"}, {"Похищение жизни",5,"1к8+ИНТ, лечит вас на половину"},
    {"Щит предков",5,"половина входящего урона на 15 ходов"}, {"Страх",4,"отпугивает врагов в поле зрения"},
    {"Исцеляющая руна",7,"лечит и снимает один недуг"}
};
static const struct { const char *n; int dn, ds, hit; } WP[] = {
    {"Кулаки",1,2,0}, {"Дубина",1,5,0}, {"Кинжал",1,4,2}, {"Короткий меч",1,6,1}, {"Копье",1,8,0},
    {"Длинный меч",1,8,1}, {"Боевой топор",1,10,-1}, {"Боевой молот",2,5,-1}, {"Двуручный меч",2,6,-2}
};
#define NWP 9
static const struct { const char *n; int v; } ARM[] = {
    {"Лохмотья",0}, {"Стеганый камзол",1}, {"Кожаная броня",2}, {"Клепаная кожа",3}, {"Кольчуга",4}, {"Латы",6}
};
#define NARM 6
enum { F_ALIVE, F_PLAGUE, F_BANDITS, F_WAR, F_MISSING, F_RENEGED, F_DUNGEON, F_OLD,
       F_CHILDBIRTH, F_LEFT };
static const char *FATE[] = {"жив и здоров","умер от Серой Чумы","убит разбойниками","пал в последней войне",
    "исчез в пустошах","отрекся от вас","гниет в подземелье","умер от старости",
    "умерла при родах","ушёл из семьи"};
static const char *FATE_SHORT[] = {"жив","чума","разбойники","война","пропал","отрёкся","подземелье","старость",
    "роды","ушёл"};

typedef struct { const char *n; char ch; u8 col; int hp, dn, ds, def, xp, lv; } MInfo;
enum { M_RAT, M_WOLF, M_GOBLIN, M_BANDIT, M_SKEL, M_SPIDER, M_ORC, M_WRAITH, M_OGRE, M_TROLL,
       M_GHOUL, M_BASILISK, M_BOGWITCH, M_GIANT, M_BASEN,
       M_CHIEF = M_BASEN, M_DRAGON, M_LICH, M_HYDRA, M_NPC };
static const MInfo MI[] = {
    {"гигантская крыса",'r',33,4,1,3,0,3,1}, {"волк",'w',37,9,1,6,1,6,1}, {"гоблин",'g',92,8,1,6,1,6,1},
    {"разбойник",'b',91,12,1,8,2,9,2}, {"скелет",'s',97,12,1,6,2,9,2}, {"гигантский паук",'S',35,14,1,8,1,12,3},
    {"орк",'o',32,20,1,10,2,14,3}, {"призрак",'W',96,18,2,6,3,20,5}, {"огр",'O',33,34,2,6,1,25,5},
    {"тролль",'Y',31,45,2,8,2,40,7},
    {"гуль",'g',91,18,2,5,1,14,4}, {"базилиск",'B',92,22,1,7,2,18,5},
    {"болотная ведьма",'W',35,16,1,6,1,16,4}, {"лесной гигант",'G',33,42,2,7,2,28,6},
    {"вождь огров",'O',95,50,2,8,3,60,99}, {"древний дракон",'D',91,100,2,8,4,200,99},
    {"лич",'L',95,80,2,6,4,200,99}, {"гидра",'H',92,110,2,8,3,200,99}, {"житель",'@',96,10,1,3,0,0,99}
};
enum { R_NONE, R_MERCH, R_HEAL, R_INN, R_ELDER, R_KIN, R_VILL, R_SMITH, R_CHILD, R_GUARD, R_MOM, R_DAD };
static const char NPCCH[] = "?MhIEKvscGmf";
static const char *ROLEN[] = {"", "торговец", "лекарь", "трактирщик", "старейшина", "родственник", "житель", "кузнец", "ребёнок", "страж", "мать", "отец"};

/* ================= STATE ================= */
typedef struct { int w, h; u8 t[MH][MW]; u8 seen[MH][MW]; u8 vis[MH][MW]; } Map;
typedef struct { int x, y, type, cleared, maxd, known, bosstype; char name[40]; } Site;
enum { S_TOWN, S_DUNG, S_LAIR };
typedef struct { int x, y, hp, mhp, type, hostile, role, boss, awake, alive; char name[40]; } Ent;
enum { KIN_MOTHER, KIN_FATHER, KIN_SIBLING, KIN_GRANDPARENT, KIN_AUNT_UNCLE, KIN_COUSIN, KIN_OTHER };
typedef struct {
    char rel[40], name[24];
    int age, fate, kind, parent, parent2;
} Kin;
typedef struct {
    char name[24]; int race, origin, age;
    int st[6], hp, mhp, mp, mmp, food, water, energy;
    int sk[NSK], ab[2], nab; u32 tr; int dis[ND];
    int x, y, xp, lvl, gold, ration, flask, potion, bandage, arrow, wood, herb, gem, wpn, arm, berserk, ward;
    /* The exact lifespan is deliberately hidden from the interface.
     * life_total is the secret number allotted at birth; life_mod is changed
     * by future life events. The playable part is half of that total. */
    int life_total, life_mod, next_milestone;
    /* Unscaled adult maximums; childhood rescales them to age. */
    int mhp0, mmp0;
    int path, apt; /* chosen learning path and aptitude bitmask */
} Pl;
enum { LK_OW, LK_TOWN, LK_DUNG, LK_WILD, LK_HOUSE };

static Map ow, loc, hmap; static Map *cur = &ow;
static signed char sg[MH][MW];
static Site sites[MAXS]; static int nsite, lair_i = -1, kin_town = -1, kin_idx = -1;
static Ent E[MAXE];
enum { UP_PARENTS, UP_RELATIVES, UP_ORPHANAGE };
static Pl P; static Kin fam[FAM_MAX]; static int nfam; static int pr[NSK];
static int hero_mother = -1, hero_father = -1, caregiver_idx = -1, upbringing = UP_ORPHANAGE;
static int ox, oy, lk, csite, cdepth, quest, dead, victory, g_quit, kills, kin_done;
static int chouse;                    /* current house index while indoors */
static int hdx[6], hdy[6];            /* town-side coordinates of the six doors */
static int hdex, hdey;                /* interior exit door of the current house */
static Ent parkE[MAXE];               /* town entities parked while inside a house */
static int family_rich, parent_gift;  /* family wealth and the one-time parent gift */
static int sux, suy, sdx, sdy;
static long ticks; static char cause[80];
static int show_hints = 1; /* side-panel control hints; saved in settings */
/* Tiles reserved for guaranteed wild-map routes. Entities are not placed on
 * these tiles during generation, so a friendly NPC cannot seal the only path. */
static u8 wild_reserved[MH][MW];

static int has(int t) { return (P.tr >> t) & 1; }
static int md(int s) { return (s - 10) >> 1; }
static int life_limit(void) {
    /* A zero value is useful for small unit-test fixtures; real characters
     * always receive a secret lifespan in roll_char(). */
    if (P.life_total <= 0) return 1000000;
    int limit = (P.life_total + P.life_mod) / 2;
    return limit < 0 ? 0 : limit;
}
static int early_child(void) { return P.age < INFANT_AGE; }
static void msg(const char *f, ...);
/* Childhood scales the body: a toddler has a fraction of adult health and
 * mana, growing steadily to full values at 16. Fixtures that leave mhp0
 * unset keep their own maximums. */
static int child_val(int base, int fl) {
    if (P.age >= CHILDHOOD_AGE || base <= fl) return base;
    return fl + (base - fl) * P.age / CHILDHOOD_AGE;
}
static void rescale_child(void) {
    if (P.mhp0 > 0) P.mhp = child_val(P.mhp0, 2);
    if (P.mmp0 > 0) P.mmp = child_val(P.mmp0, 1);
    if (dead) return;
    if (P.hp > P.mhp) P.hp = P.mhp;
    if (P.mp > P.mmp) P.mp = P.mmp;
}
/* Inventory slots: a child carries very little; at 16 there is no limit. */
static int slots_used(void) { return P.ration + P.flask + P.potion + P.bandage + P.arrow + P.wood + P.herb; }
static int slots_max(void) { return P.age >= CHILDHOOD_AGE ? 9999 : 1 + P.age * 7 / CHILDHOOD_AGE; }
static int take_ok(int n) { return slots_used() + n <= slots_max(); }
static void no_room(void) { msg("Несёшь слишком много: в детстве вмещается лишь %d.", slots_max()); }
static int is_apt(int k) { return (P.apt >> k) & 1; }
static const char *age_stage(void) {
    if (P.age < INFANT_AGE) return "раннее детство";
    if (P.age < 12) return "детство";
    if (P.age < CHILDHOOD_AGE) return "юность";
    if (P.age < 45) return "взрослый возраст";
    if (P.age < 65) return "зрелость";
    return "старость";
}
static int owx(void) { return lk == LK_OW ? P.x : ox; }
static int owy(void) { return lk == LK_OW ? P.y : oy; }

/* ================= MESSAGES / TERMINAL ================= */
static char ML[6][256];
static void msg(const char *f, ...) {
    va_list a; va_start(a, f);
    memmove(ML[0], ML[1], 5 * sizeof ML[0]);
    vsnprintf(ML[5], sizeof ML[5], f, a); va_end(a);
}

/* Age is derived from game minutes: one in-game hour is one year of life.
 * The exact lifespan remains secret; reaching the playable half ends life. */
static void update_age(void) {
    int new_age = (int)(ticks / TICKS_PER_HOUR);
    if (new_age < 0) new_age = 0;
    P.age = new_age;
    rescale_child();
    while (!dead && P.next_milestone && P.age >= P.next_milestone) {
        if (P.next_milestone == INFANT_AGE) {
            msg("Тебе исполнилось %d. Теперь ты можешь ходить и действовать сам.", INFANT_AGE);
            P.next_milestone = CHILDHOOD_AGE;
        } else if (P.next_milestone == CHILDHOOD_AGE) {
            msg("Тебе исполнилось %d. Детство позади — теперь ты сам решаешь свой путь.", CHILDHOOD_AGE);
            P.next_milestone = 30;
        } else if (P.next_milestone == 30) {
            msg("Третья декада жизни. Опыт и выбор становятся опирой.");
            P.next_milestone = 45;
        } else if (P.next_milestone == 45) {
            msg("Сорок пять лет. Дорога впереди короче, но не менее важна.");
            P.next_milestone = 0;
        } else P.next_milestone = 0;
    }
    if (!dead && P.age >= life_limit()) {
        dead = 1; P.hp = 0; snprintf(cause, sizeof cause, "старость");
        msg("Твоя жизнь подошла к концу.");
    }
}

enum { KEY_UP = 256, KEY_DOWN, KEY_RIGHT, KEY_LEFT, KEY_HOME, KEY_END, KEY_OTHER,
       KEY_KP5, KEY_PGUP, KEY_PGDN, KEY_INS, KEY_DEL };
static int term_cols = 80, term_rows = 24, pending_key = -1;
static volatile sig_atomic_t resize_pending = 1, stop_pending = 0;
static void (*screen_redraw)(void);
static void on_resize(int sig) { (void)sig; resize_pending = 1; }
static void on_stop(int sig) { (void)sig; stop_pending = 1; }

static int env_size(const char *name, int fallback) {
    const char *s = getenv(name); int n = s ? atoi(s) : 0;
    return n > 0 ? n : fallback;
}
static void term_size(void) {
    struct winsize ws; int c = 0, r = 0;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0) { c = ws.ws_col; r = ws.ws_row; }
    if ((!c || !r) && ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) == 0) {
        if (!c) c = ws.ws_col;
        if (!r) r = ws.ws_row;
    }
    if (!c) c = env_size("COLUMNS", 80);
    if (!r) r = env_size("LINES", 24);
    term_cols = imin(c, 1000); term_rows = imin(r, 300);
}
static struct termios oldt; static int rawon;
static void term_restore(void) {
    if (rawon) tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
    printf("\033[0m\033[?25h\033[?7h\033[?1049l\n"); fflush(stdout);
}
static void term_init(void) {
    term_size();
    struct sigaction sa; memset(&sa, 0, sizeof sa); sigemptyset(&sa.sa_mask);
    sa.sa_handler = on_resize; sigaction(SIGWINCH, &sa, 0);
    sa.sa_handler = on_stop; sigaction(SIGINT, &sa, 0); sigaction(SIGTERM, &sa, 0);
    if (tcgetattr(STDIN_FILENO, &oldt) == 0) {
        struct termios t = oldt; t.c_lflag &= ~(ICANON | ECHO); t.c_iflag &= ~IXON;
        t.c_cc[VMIN] = 1; t.c_cc[VTIME] = 0;
        if (tcsetattr(STDIN_FILENO, TCSANOW, &t) == 0) rawon = 1;
    }
    printf("\033[?1049h\033[?7l\033[2J\033[H\033[?25l"); fflush(stdout);
    atexit(term_restore);
}
static void page(void) { printf("\033[0m\033[2J\033[H"); }

/* poll() lets SIGWINCH redraw even while waiting for a key. The short escape
 * timeout distinguishes Esc from arrow keys without blocking the menu. */
static int read_key_byte(unsigned char *c, int timeout) {
    struct pollfd p = {STDIN_FILENO, POLLIN, 0};
    for (;;) {
        if (stop_pending) { g_quit = 1; return -1; }
        if (resize_pending) {
            resize_pending = 0; term_size();
            if (screen_redraw) screen_redraw();
        }
        int n = poll(&p, 1, timeout);
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        if (!n) return 0;
        if (p.revents & POLLNVAL) return -1;
        if (p.revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t r = read(STDIN_FILENO, c, 1);
            if (r > 0) return 1;
            if (r < 0 && errno == EINTR) continue;
            return -1;
        }
    }
}
/* timeout < 0 waits forever; a timed wait returns -1 so the main loop can
 * tick the real-time clock and redraw without a keypress. */
static int getkey_t(int timeout) {
    if (g_quit) return 0;
    unsigned char c, s;
    if (pending_key >= 0) { int k = pending_key; pending_key = -1; return k; }
    int r = read_key_byte(&c, timeout);
    if (r == 0) return -1;
    if (r < 1) { g_quit = 1; return 0; }
    if (c >= 0xc2 && c <= 0xf4) {
        int bytes = c <= 0xdf ? 2 : c <= 0xef ? 3 : 4; unsigned char next;
        if (read_key_byte(&next, 70) < 1) return KEY_OTHER;
        if ((next & 0xc0) != 0x80) { pending_key = next; return KEY_OTHER; }
        if (c == 0xd0 && (next == 0xb4 || next == 0x94)) return 'y';
        if (c == 0xd0 && (next == 0xbd || next == 0x9d)) return 'n';
        for (int i = 2; i < bytes; i++) {
            if (read_key_byte(&next, 70) < 1) return KEY_OTHER;
            if ((next & 0xc0) != 0x80) { pending_key = next; return KEY_OTHER; }
        }
        return KEY_OTHER;
    }
    if (c != 27) return c;
    int n = read_key_byte(&s, 70);
    if (n == 0) return 27;
    if (n < 0) { g_quit = 1; return 0; }
    if (s != '[' && s != 'O') { pending_key = s; return 27; }
    int arg = 0;
    for (;;) {
        n = read_key_byte(&s, 70);
        if (n == 0) return 27;
        if (n < 0) { g_quit = 1; return 0; }
        if (s >= '0' && s <= '9') { arg = arg * 10 + s - '0'; continue; }
        if (s == ';') continue;
        switch (s) {
            case 'A': return KEY_UP; case 'B': return KEY_DOWN;
            case 'C': return KEY_RIGHT; case 'D': return KEY_LEFT;
            case 'H': return KEY_HOME; case 'F': return KEY_END;
            case 'E': return KEY_KP5; /* numpad 5 with NumLock off (SS3/CSI) */
            case 'u': return KEY_KP5; /* SS3 keypad 5 on terminals using p-y codes */
            case '~':
                if (arg == 1 || arg == 7) return KEY_HOME;  /* KP7 */
                if (arg == 4 || arg == 8) return KEY_END;   /* KP1 */
                if (arg == 5) return KEY_PGUP;              /* KP9 */
                if (arg == 6) return KEY_PGDN;              /* KP3 */
                if (arg == 2) return KEY_INS;               /* KP0 */
                if (arg == 3) return KEY_DEL;               /* KP. */
                return KEY_OTHER;
            default: return KEY_OTHER; /* F1-F4 (P/Q/R/S) and the rest */
        }
    }
}
static int getkey(void) { return getkey_t(-1); }

static int wait_key(void) { fflush(stdout); return getkey(); }

/* Count terminal columns, not bytes. The UI uses ASCII and single-width
 * Cyrillic glyphs; ANSI SGR is ignored. This also prevents UTF-8 clipping. */
static int ansi_len(const char *s) {
    if ((unsigned char)s[0] != 27 || s[1] != '[') return 0;
    int n = 2; while (s[n] && (unsigned char)s[n] >= 0x20 && (unsigned char)s[n] <= 0x3f) n++;
    if (s[n] >= 0x40 && s[n] <= 0x7e) return n + 1;
    return 0;
}
static int utf_len(const unsigned char *s) {
    if (s[0] >= 0xc2 && s[0] <= 0xdf && s[1] >= 0x80 && s[1] <= 0xbf) return 2;
    if (s[0] >= 0xe0 && s[0] <= 0xef && s[1] >= 0x80 && s[1] <= 0xbf && s[2] >= 0x80 && s[2] <= 0xbf) return 3;
    if (s[0] >= 0xf0 && s[0] <= 0xf4 && s[1] >= 0x80 && s[1] <= 0xbf && s[2] >= 0x80 && s[2] <= 0xbf && s[3] >= 0x80 && s[3] <= 0xbf) return 4;
    return 1;
}
static int text_width(const char *s) {
    int w = 0; while (*s) {
        int n = ansi_len(s); if (n) { s += n; continue; }
        if (*s == '\n' || *s == '\r') { s++; continue; }
        s += utf_len((const unsigned char *)s); w++;
    } return w;
}
static char *fit(const char *s, int width, int pad) {
    static char b[8192]; int pos = 0, used = 0, total = text_width(s), limit;
    if (width < 0) width = 0;
    limit = width;
    if (total > width && width >= 4) limit = width - 3;
    while (*s && pos < (int)sizeof b - 8) {
        int n = ansi_len(s);
        if (n) { if (pos + n < (int)sizeof b - 8) { memcpy(b + pos, s, n); pos += n; } s += n; continue; }
        if (*s == '\n' || *s == '\r') { s++; continue; }
        n = utf_len((const unsigned char *)s);
        if (used >= limit) { s += n; continue; }
        if (pos + n >= (int)sizeof b - 8) break;
        memcpy(b + pos, s, n); pos += n; s += n; used++;
    }
    if (total > width && width >= 4) { memcpy(b + pos, "...", 3); pos += 3; used += 3; }
    if (pad) while (used < width && pos < (int)sizeof b - 2) { b[pos++] = ' '; used++; }
    b[pos] = 0; return b;
}
static void ui_at(int row, int col, int width, const char *color, const char *s) {
    if (row < 1 || row > term_rows || col < 1 || col > term_cols || width < 1) return;
    width = imin(width, term_cols - col + 1);
    printf("\033[%d;%dH%s%s\033[0m", row, col, color, fit(s, width, 1));
}
static void ui_center(int row, int width, const char *color, const char *s) {
    int w = text_width(s); if (w > term_cols - 2) w = term_cols - 2;
    if (w < 1) return;
    int col = (term_cols - w) / 2 + 1;
    if (width > 0) { w = imin(width, term_cols - 2); col = (term_cols - w) / 2 + 1; }
    ui_at(row, col, w, color, s);
}
static void upper_first(char *s) {
    unsigned char *p = (unsigned char *)s;
    if (p[0] < 0x80) { if (p[0] >= 'a' && p[0] <= 'z') p[0] -= 32; return; }
    if (p[0] == 0xd0 && p[1] >= 0xb0 && p[1] <= 0xbf) { p[0] = 0xd0; p[1] -= 0x20; }
    else if (p[0] == 0xd1 && p[1] >= 0x80 && p[1] <= 0x8f) { p[0] = 0xd0; p[1] += 0x20; }
    else if (p[0] == 0xd1 && p[1] == 0x91) { p[0] = 0xd0; p[1] = 0x81; }
}

/* Russian is the only selectable language. The setting is stored separately
 * from the game; an absent or unreadable file simply defaults to Russian. */
enum { LANG_RU };
static int language = LANG_RU;
static const char *language_codes[] = {"ru"};
static const char *language_names[] = {"Русский"};
static void settings_path(char *b, size_t n) {
    const char *xdg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    if (xdg && *xdg) snprintf(b, n, "%s/runewaste/settings", xdg);
    else if (home && *home) snprintf(b, n, "%s/.config/runewaste/settings", home);
    else b[0] = 0;
}
static void mkdir_parents(const char *path) {
    char b[1024]; snprintf(b, sizeof b, "%s", path);
    for (char *p = b + 1; *p; p++) if (*p == '/') { *p = 0; mkdir(b, 0700); *p = '/'; }
}
static void load_settings(void) {
    char path[1024], line[128]; settings_path(path, sizeof path); if (!path[0]) return;
    FILE *f = fopen(path, "r"); if (!f) return;
    show_hints = 1;
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (strcmp(line, "language=ru") == 0) language = LANG_RU;
        else if (strcmp(line, "hints=0") == 0) show_hints = 0;
        else if (strcmp(line, "hints=1") == 0) show_hints = 1;
    }
    fclose(f);
}
static int save_settings(void) {
    char path[1024]; settings_path(path, sizeof path); if (!path[0]) return 0;
    mkdir_parents(path); FILE *f = fopen(path, "w"); if (!f) return 0;
    int ok = fprintf(f, "language=%s\nhints=%d\n", language_codes[language], show_hints ? 1 : 0) >= 0;
    if (fclose(f) != 0) ok = 0;
    return ok;
}

/* ================= NAMES ================= */
static void gen_name(char *b) {
    static const char *a[] = {"Al","Bre","Cor","Dra","El","Fen","Gor","Hal","Is","Jor","Kel","Lor","Mor","Nar","Or","Pel","Quin","Ral","Sev","Tor","Ul","Vor","Wen","Yar","Zan"};
    static const char *m[] = {"a","e","i","o","u","an","en","ar","or","ia"};
    static const char *z[] = {"dan","th","rin","ric","wyn","mir","gar","lis","dor","vek","nor","la","ra","s"};
    sprintf(b, "%s%s%s", a[rnd(25)], m[rnd(10)], z[rnd(14)]);
}
static const char *compass(int dx, int dy) {
    int ax = abs(dx), ay = abs(dy);
    if (ay * 2 < ax) return dx > 0 ? "восток" : "запад";
    if (ax * 2 < ay) return dy > 0 ? "юг" : "север";
    if (dx > 0) return dy > 0 ? "юго-восток" : "северо-восток";
    return dy > 0 ? "юго-запад" : "северо-запад";
}

/* ================= FORWARD DECLS ================= */
static int advance(int n);
static void action_turn(int cost);
static int infant_block(const char *action);
static const char *upbringing_text(void);
static void change_lifespan(int delta, const char *reason);
static void fov(void);
static void start_wild(int ambush);
static void leave_local(void);
static void talk(Ent *e);
void draw(void);
static void ui_frame(void);
static void bar(char *b, int c, int m, int w);
static const char *lvl3(int v, int hi, int mid, int lo, const char *a, const char *b, const char *c, const char *d);

/* ================= ENTITIES ================= */
static int ent_at(int x, int y) {
    for (int i = 0; i < MAXE; i++) if (E[i].alive && E[i].x == x && E[i].y == y) return i;
    return -1;
}
static int spawn(int type, int x, int y, int awake) {
    for (int i = 0; i < MAXE; i++) if (!E[i].alive) {
        Ent *e = &E[i]; memset(e, 0, sizeof *e);
        e->alive = 1; e->x = x; e->y = y; e->type = type; e->hp = e->mhp = MI[type].hp;
        e->hostile = type != M_NPC; e->awake = awake;
        snprintf(e->name, sizeof e->name, "%s", MI[type].n);
        return i;
    }
    return -1;
}
static void clear_ents(void) { fast_fill(E, 0, sizeof E); }
static int pick_monster(int danger) {
    for (int i = 0; i < 200; i++) {
        int t = rnd(M_BASEN);
        if (MI[t].lv <= danger && (MI[t].lv >= danger - 3 || pct(15))) return t;
    }
    return M_RAT;
}
static int rand_free(int *x, int *y, int mind, int maxd) {
    for (int i = 0; i < 400; i++) {
        int a = rnd(cur->w), b = rnd(cur->h), d = cheb(a, b, P.x, P.y);
        int t = cur->t[b][a];
        if (d < mind || d > maxd || !TI[t].pass || t == T_SHRINE || t == T_WELL ||
            t == T_UP || t == T_DOWN || ent_at(a, b) >= 0 ||
            (lk == LK_WILD && wild_reserved[b][a])) continue;
        *x = a; *y = b; return 1;
    }
    return 0;
}
static void spawn_npc(int role, int x, int y) {
    int i = spawn(M_NPC, x, y, 0); if (i < 0) return;
    E[i].role = role; gen_name(E[i].name); E[i].hostile = 0;
}
static void spawn_boss(int si, int x, int y) {
    static const char *epi[] = {"Пепельный","Пустой","Кровавый Язык","Бессмертный","из Пепла","Бич Драконов","Иссохший","Черепоносец"};
    Site *s = &sites[si]; int t = s->type == S_LAIR ? s->bosstype : M_CHIEF;
    int i = spawn(t, x, y, 0); if (i < 0) return;
    char nm[24]; gen_name(nm); snprintf(E[i].name, sizeof E[i].name, "%s %s", nm, epi[rnd(8)]);
    E[i].boss = s->type == S_LAIR ? 2 : 1;
}

/* ================= WORLD GEN ================= */
static int place_site(int type) {
    static const char *pre[] = {"Склеп","Пещеры","Руины","Курган","Цитадель","Катакомбы","Шахты","Лощина"};
    static const char *suf[] = {"брод","град","хольм","вик","гавань","озеро"};
    for (int t = 0; t < 3000 && nsite < MAXS; t++) {
        int x = range(3, MW - 4), y = range(3, MH - 4), tt = ow.t[y][x];
        if (!TI[tt].pass || tt == T_MOUNT || sg[y][x]) continue;
        int ok = 1;
        for (int i = 0; i < nsite; i++) if (cheb(x, y, sites[i].x, sites[i].y) < 6) ok = 0;
        if (!ok) continue;
        if (type == S_LAIR && nsite && cheb(x, y, sites[0].x, sites[0].y) < 45) continue;
        Site *s = &sites[nsite]; memset(s, 0, sizeof *s);
        s->x = x; s->y = y; s->type = type; char nm[24]; gen_name(nm);
        if (type == S_TOWN) snprintf(s->name, sizeof s->name, "%s%s", nm, suf[rnd(6)]);
        else if (type == S_DUNG) { snprintf(s->name, sizeof s->name, "%s: %s", pre[rnd(8)], nm); s->maxd = range(2, 3); }
        else { snprintf(s->name, sizeof s->name, "Логово: %s", nm); s->maxd = 1; s->bosstype = M_DRAGON + rnd(3); }
        sg[y][x] = (signed char)(nsite + 1);
        return nsite++;
    }
    return -1;
}
static void gen_world(void) {
    fast_fill(&ow, 0, sizeof ow); fast_fill(sg, 0, sizeof sg); nsite = 0;
    kin_town = -1; kin_done = 0; quest = 0; kills = 0; lair_i = -1;
    ow.w = MW; ow.h = MH; u32 ws = (u32)rnd64();
    for (int y = 0; y < MH; y++) for (int x = 0; x < MW; x++) {
        float e = fbm(x * .05f, y * .05f, ws), m = fbm(x * .07f + 100, y * .07f + 100, ws + 1);
        float t = (float)y / MH + (0.5f - e) * 0.3f; int b;
        if (e < 0.40f) b = T_WATER;
        else if (e > 0.66f) b = T_MOUNT;
        else if (e > 0.58f) b = t < 0.2f ? T_SNOW : T_HILL;
        else if (t < 0.2f) b = m > 0.5f ? T_FOREST : T_SNOW;
        else if (t > 0.78f && m < 0.5f) b = T_DESERT;
        else if (m > 0.55f) b = T_FOREST;
        else if (m > 0.5f && e < 0.46f) b = T_SWAMP;
        else b = T_PLAIN;
        ow.t[y][x] = (u8)b;
    }
    place_site(S_TOWN);
    for (int i = 0; i < 8; i++) place_site(S_TOWN);
    for (int i = 0; i < 18; i++) place_site(S_DUNG);
    for (int i = 0; i < 3; i++) {
        int li = place_site(S_LAIR);
        if (li >= 0 && lair_i < 0) lair_i = li;
    }
    if (nsite == 0) {
        Site *s = &sites[0]; memset(s, 0, sizeof *s);
        s->x = MW / 2; s->y = MH / 2; s->type = S_TOWN;
        snprintf(s->name, sizeof s->name, "Начальный град");
        ow.t[s->y][s->x] = T_PLAIN; sg[s->y][s->x] = 1; nsite = 1;
    }
    sites[0].known = 1;
    if (nsite > 1 && kin_idx >= 0) {
        for (int t = 0; t < 50; t++) { int i = rnd(nsite); if (i && sites[i].type == S_TOWN) { kin_town = i; break; } }
        if (kin_town < 0) kin_town = 0;
    }
}

/* ---- local maps ---- */
static void carve(Map *m, int x0, int y0, int w, int h) {
    for (int y = y0; y < y0 + h; y++) for (int x = x0; x < x0 + w; x++) m->t[y][x] = T_FLOOR;
}
static int danger_level(void) { return P.lvl + cdepth - 1 + (lk == LK_DUNG && sites[csite].type == S_LAIR ? 3 : 0); }
static void loot_chest(void);

static void gen_dungeon(int si, int depth, int arrive_down) {
    Site *s = &sites[si]; Map *m = &loc;
    fast_fill(m, 0, sizeof *m); m->w = 64; m->h = 32;
    fast_fill(m->t, T_WALL, sizeof m->t); clear_ents();
    int rx[14], ry[14], rw[14], rh[14], nr = 0, want = s->type == S_LAIR ? 7 : 9;
    for (int t = 0; t < 400; t++) {
        if (nr >= want + (s->type == S_LAIR)) break;
        int big = (s->type == S_LAIR && nr == want);
        int w = big ? 18 : range(4, 10), h = big ? 9 : range(3, 6);
        int x = range(1, m->w - w - 1), y = range(1, m->h - h - 1), ok = 1;
        for (int i = 0; i < nr; i++)
            if (x < rx[i] + rw[i] + 2 && rx[i] < x + w + 2 && y < ry[i] + rh[i] + 2 && ry[i] < y + h + 2) ok = 0;
        if (!ok) continue;
        carve(m, x, y, w, h); rx[nr] = x; ry[nr] = y; rw[nr] = w; rh[nr] = h; nr++;
    }
    /* Keep staircase routing valid even on an unusually unlucky layout. */
    if (nr == 0) {
        rx[0] = 2; ry[0] = 2; rw[0] = 8; rh[0] = 5; carve(m, 2, 2, 8, 5); nr = 1;
    }
    if (nr == 1) {
        rx[1] = m->w - 10; ry[1] = m->h - 8; rw[1] = 8; rh[1] = 5;
        carve(m, rx[1], ry[1], rw[1], rh[1]); nr = 2;
    }
    for (int i = 1; i < nr; i++) {
        int x1 = rx[i-1] + rw[i-1] / 2, y1 = ry[i-1] + rh[i-1] / 2, x2 = rx[i] + rw[i] / 2, y2 = ry[i] + rh[i] / 2;
        for (int x = imin(x1, x2); x <= imax(x1, x2); x++) m->t[y1][x] = T_FLOOR;
        for (int y = imin(y1, y2); y <= imax(y1, y2); y++) m->t[y][x2] = T_FLOOR;
    }
    sux = rx[0] + rw[0] / 2; suy = ry[0] + rh[0] / 2; m->t[suy][sux] = T_UP;
    int L = nr - 1; sdx = rx[L] + rw[L] / 2; sdy = ry[L] + rh[L] / 2;
    P.x = sux; P.y = suy;
    int danger = P.lvl + depth - 1 + (s->type == S_LAIR ? 3 : 0);
    if (depth < s->maxd) m->t[sdy][sdx] = T_DOWN;
    if (arrive_down && depth < s->maxd) { P.x = sdx; P.y = sdy; }
    for (int i = 1; i < nr; i++) {
        int n = rnd(3) + (depth > 1);
        for (int k = 0; k < n; k++) {
            int x = range(rx[i], rx[i] + rw[i] - 1), y = range(ry[i], ry[i] + rh[i] - 1);
            if (ent_at(x, y) < 0 && !(x == P.x && y == P.y) && m->t[y][x] == T_FLOOR) spawn(pick_monster(danger), x, y, 0);
        }
        if (i != L && pct(35)) {
            int x = range(rx[i], rx[i] + rw[i] - 1), y = range(ry[i], ry[i] + rh[i] - 1);
            if (m->t[y][x] == T_FLOOR) m->t[y][x] = T_CHEST;
        }
    }
    if (depth == s->maxd) {
        if (!s->cleared) spawn_boss(si, sdx, sdy);
        int x = rx[L] + 1, y = ry[L] + 1; if (m->t[y][x] == T_FLOOR) m->t[y][x] = T_CHEST;
        if (s->type == S_LAIR) for (int k = 0; k < 3; k++) {
            int gx = range(rx[L], rx[L] + rw[L] - 1), gy = range(ry[L], ry[L] + rh[L] - 1);
            if (ent_at(gx, gy) < 0 && m->t[gy][gx] == T_FLOOR) spawn(pick_monster(danger), gx, gy, 0);
        }
    }
}

static int town_reachable(Map *m, int sx, int sy, int tx, int ty) {
    static u8 seen[MH][MW];
    static int queue[MH * MW];
    if (sx < 0 || sy < 0 || tx < 0 || ty < 0 || sx >= m->w || sy >= m->h || tx >= m->w || ty >= m->h) return 0;
    memset(seen, 0, sizeof seen);
    int head = 0, tail = 0;
    seen[sy][sx] = 1; queue[tail++] = sy * m->w + sx;
    static const int dx[4] = {1, -1, 0, 0}, dy[4] = {0, 0, 1, -1};
    while (head < tail) {
        int p = queue[head++], x = p % m->w, y = p / m->w;
        if (x == tx && y == ty) return 1;
        for (int d = 0; d < 4; d++) {
            int nx = x + dx[d], ny = y + dy[d];
            if (nx < 0 || ny < 0 || nx >= m->w || ny >= m->h || seen[ny][nx] || !TI[m->t[ny][nx]].pass) continue;
            seen[ny][nx] = 1; queue[tail++] = ny * m->w + nx;
        }
    }
    return 0;
}
static void town_carve_path(Map *m, int sx, int sy, int tx, int ty) {
    int x = sx, y = sy;
    while (x != tx) {
        x += sgn(tx - x);
        if (m->t[y][x] == T_WALL) m->t[y][x] = T_DOOR;
        else if (!TI[m->t[y][x]].pass) m->t[y][x] = T_GRASS;
    }
    while (y != ty) {
        y += sgn(ty - y);
        if (m->t[y][x] == T_WALL) m->t[y][x] = T_DOOR;
        else if (!TI[m->t[y][x]].pass) m->t[y][x] = T_GRASS;
    }
}
/* Carve and reserve a four-direction route on a wild map. Unlike a town
 * fallback, this preserves the local biome instead of replacing obstacles
 * with grass. The reserved tiles are kept clear of newly spawned entities. */
static void wild_path(Map *m, int sx, int sy, int tx, int ty, int base) {
    int x = sx, y = sy;
    wild_reserved[y][x] = 1;
    while (x != tx) {
        x += sgn(tx - x);
        if (!TI[m->t[y][x]].pass) m->t[y][x] = (u8)base;
        wild_reserved[y][x] = 1;
    }
    while (y != ty) {
        y += sgn(ty - y);
        if (!TI[m->t[y][x]].pass) m->t[y][x] = (u8)base;
        wild_reserved[y][x] = 1;
    }
}
static int town_npc_free(Map *m, int x, int y) {
    if (x < 0 || y < 0 || x >= m->w || y >= m->h || ent_at(x, y) >= 0 || (x == P.x && y == P.y)) return 0;
    int t = m->t[y][x];
    if (!TI[t].pass || t == T_DOOR || t == T_WELL || t == T_SHRINE) return 0;
    /* Do not let a resident stand in the single tile behind a door. */
    for (int yy = y - 1; yy <= y + 1; yy++) for (int xx = x - 1; xx <= x + 1; xx++) {
        if (xx >= 0 && yy >= 0 && xx < m->w && yy < m->h && m->t[yy][xx] == T_DOOR) return 0;
    }
    return 1;
}
static int town_spawn_random(int role) {
    for (int i = 0; i < 500; i++) {
        int x = rnd(loc.w), y = rnd(loc.h);
        if (cheb(x, y, P.x, P.y) < 3) continue;
        if (town_npc_free(&loc, x, y)) { spawn_npc(role, x, y); return 1; }
    }
    return 0;
}
static int town_decor_free(Map *m, int x, int y) {
    if (x < 0 || y < 0 || x >= m->w || y >= m->h || m->t[y][x] != T_GRASS || ent_at(x, y) >= 0) return 0;
    if (cheb(x, y, P.x, P.y) < 3) return 0;
    for (int yy = y - 1; yy <= y + 1; yy++) for (int xx = x - 1; xx <= x + 1; xx++) {
        if (xx >= 0 && yy >= 0 && xx < m->w && yy < m->h && m->t[yy][xx] == T_DOOR) return 0;
    }
    return 1;
}
static void gen_town(int si) {
    Map *m = &loc; fast_fill(m, 0, sizeof *m); m->w = 46; m->h = 22; clear_ents();
    for (int y = 0; y < m->h; y++) for (int x = 0; x < m->w; x++) m->t[y][x] = T_GRASS;
    /* Six homes leave broad streets between them. The central street and
     * the spaces around every door are always available. */
    const int rectangles[6][4] = {
        {3, 3, 8, 5}, {19, 3, 8, 5}, {35, 3, 8, 5},
        {3, 11, 8, 5}, {19, 11, 8, 5}, {35, 11, 8, 5}
    };
    int bx[6], by[6], bw[6], bh[6];
    for (int i = 0; i < 6; i++) {
        int x = rectangles[i][0], y = rectangles[i][1], w = rectangles[i][2], h = rectangles[i][3];
        bx[i] = x; by[i] = y; bw[i] = w; bh[i] = h;
        for (int yy = y; yy < y + h; yy++) for (int xx = x; xx < x + w; xx++)
            m->t[yy][xx] = (yy == y || yy == y + h - 1 || xx == x || xx == x + w - 1) ? T_WALL : T_FLOOR;
        m->t[y + h - 1][x + w / 2] = T_DOOR;
        hdx[i] = x + w / 2; hdy[i] = y + h - 1;
    }
    /* Town trees are scenery with a passable tile. Wild trees remain solid. */
    for (int y = 0; y < m->h; y++) for (int x = 0; x < m->w; x++)
        if (m->t[y][x] == T_GRASS && pct(7)) m->t[y][x] = T_TREE_PASS;
    P.x = m->w / 2; P.y = m->h - 2;
    for (int y = P.y - 2; y <= P.y; y++) for (int x = P.x - 3; x <= P.x + 3; x++) m->t[y][x] = T_GRASS;
    /* Decorations are placed before inhabitants, so nobody is overwritten
     * by a well or an altar. */
    for (int i = 0; i < 500; i++) {
        int x = rnd(m->w), y = rnd(m->h);
        if (town_decor_free(m, x, y)) { m->t[y][x] = T_WELL; break; }
    }
    for (int i = 0; i < 500; i++) {
        int x = rnd(m->w), y = rnd(m->h);
        if (town_decor_free(m, x, y)) { m->t[y][x] = T_SHRINE; break; }
    }
    static const int roles[6] = {R_MERCH, R_HEAL, R_INN, R_ELDER, R_SMITH, R_CHILD};
    for (int i = 0; i < 6; i++) spawn_npc(roles[i], bx[i] + bw[i] / 2, by[i] + bh[i] / 2);
    for (int i = 0; i < 4; i++) town_spawn_random(i == 0 ? R_GUARD : R_VILL);
    if (si == kin_town && !kin_done && kin_idx >= 0) {
        int placed = town_spawn_random(R_KIN);
        if (!placed && town_npc_free(m, P.x + 1, P.y)) {
            spawn_npc(R_KIN, P.x + 1, P.y); placed = 1;
        }
        for (int i = 0; i < MAXE; i++) if (E[i].alive && E[i].role == R_KIN)
            snprintf(E[i].name, sizeof E[i].name, "%s", fam[kin_idx].name);
    }
    /* A final reachability pass is a guarantee, not a probabilistic hope. */
    for (int i = 0; i < 6; i++) {
        int dx = bx[i] + bw[i] / 2, dy = by[i] + bh[i] - 1;
        if (!town_reachable(m, P.x, P.y, dx, dy + 1)) town_carve_path(m, P.x, P.y, dx, dy + 1);
        if (!town_reachable(m, P.x, P.y, dx, by[i] + bh[i] / 2)) town_carve_path(m, P.x, P.y, dx, by[i] + bh[i] / 2);
    }
    for (int i = 0; i < MAXE; i++) if (E[i].alive && E[i].type == M_NPC && !town_reachable(m, P.x, P.y, E[i].x, E[i].y))
        town_carve_path(m, P.x, P.y, E[i].x, E[i].y);
}

#define FAM_HOUSE 0
static int house_of(int x, int y) {
    for (int i = 0; i < 6; i++) if (x == hdx[i] && y == hdy[i]) return i;
    return -1;
}
static void parent_spawn(int role, int kin) {
    for (int t = 0; t < 400; t++) {
        int x = rnd(hmap.w), y = rnd(hmap.h);
        if (hmap.t[y][x] != T_FLOOR || ent_at(x, y) >= 0 || cheb(x, y, P.x, P.y) < 2) continue;
        int i = spawn(M_NPC, x, y, 0); if (i < 0) return;
        E[i].role = role; E[i].hostile = 0;
        snprintf(E[i].name, sizeof E[i].name, "%s", fam[kin].name);
        return;
    }
}
/* Procedural house interiors: size, partitions and furniture vary, but the
 * layout is always reachable from the bed to the south door. */
static void gen_house(int hi) {
    Map *m = &hmap;
    for (int attempt = 0; attempt < 30; attempt++) {
        fast_fill(m, 0, sizeof *m);
        int w = range(14, 22), h = range(9, 13);
        m->w = w; m->h = h;
        for (int y = 0; y < h; y++) for (int x = 0; x < w; x++)
            m->t[y][x] = (y == 0 || y == h - 1 || x == 0 || x == w - 1) ? T_WALL : T_FLOOR;
        if (pct(70)) { /* a partition with a doorway, never on the door column */
            int px, gap = range(2, h - 3);
            do px = range(4, w - 5); while (px == w / 2);
            for (int y = 1; y < h - 1; y++) m->t[y][px] = T_WALL;
            m->t[gap][px] = T_DOOR;
        }
        int doorx = w / 2, want = range(3, 6);
        for (int i = 0, placed = 0; i < 60 && placed < want; i++) {
            int x = range(1, w - 2), y = range(1, h - 3);
            if (x == doorx || m->t[y][x] != T_FLOOR) continue;
            static const u8 furn[3] = {T_BED, T_TABLE, T_SHELF};
            m->t[y][x] = furn[rnd(3)]; placed++;
        }
        if (pct(55)) {
            int x = range(1, w - 2), y = range(1, h - 3);
            if (x != doorx && m->t[y][x] == T_FLOOR) m->t[y][x] = T_CHEST;
        }
        m->t[h - 1][doorx] = T_DOOR;
        P.x = doorx; P.y = h - 3;
        if (town_reachable(m, P.x, P.y, doorx, h - 2)) break;
        if (attempt == 29) { /* open-plan fallback */
            for (int y = 1; y < h - 1; y++) for (int x = 1; x < w - 1; x++)
                if (m->t[y][x] != T_WALL && m->t[y][x] != T_DOOR) m->t[y][x] = T_FLOOR;
            m->t[h - 1][doorx] = T_DOOR;
        }
    }
    hdex = hmap.w / 2; hdey = hmap.h - 1;
    /* The baby knows every corner of the family home; show it all at once. */
    for (int y = 0; y < hmap.h; y++) for (int x = 0; x < hmap.w; x++) m->seen[y][x] = 1;
    if (csite == 0 && hi == FAM_HOUSE) {
        if (hero_mother >= 0 && fam[hero_mother].fate == F_ALIVE) parent_spawn(R_MOM, hero_mother);
        if (hero_father >= 0 && fam[hero_father].fate == F_ALIVE) parent_spawn(R_DAD, hero_father);
    }
    cur = m; lk = LK_HOUSE; chouse = hi;
}
static void enter_house(int hi) {
    memcpy(parkE, E, sizeof E);
    clear_ents();
    gen_house(hi);
}
static void exit_house(void) {
    memcpy(E, parkE, sizeof E);
    cur = &loc; lk = LK_TOWN;
    P.x = hdx[chouse]; P.y = hdy[chouse] + 1;
}

static void start_wild(int ambush) {
    int t = ow.t[P.y][P.x]; ox = P.x; oy = P.y; cur = &loc; lk = LK_WILD; clear_ents();
    memset(wild_reserved, 0, sizeof wild_reserved);
    Map *m = &loc; fast_fill(m, 0, sizeof *m); m->w = 50; m->h = 24;
    int base = T_GRASS, dens = 6;
    switch (t) {
        case T_FOREST: dens = 26; break; case T_SWAMP: dens = 12; break;
        case T_DESERT: base = T_SAND; dens = 4; break; case T_SNOW: base = T_SNOWG; dens = 5; break;
        case T_MOUNT: case T_HILL: dens = 14; break; default: break;
    }
    for (int y = 0; y < m->h; y++) for (int x = 0; x < m->w; x++) {
        m->t[y][x] = (u8)base;
        if (pct(dens)) m->t[y][x] = (base == T_SAND || base == T_SNOWG || t == T_MOUNT || t == T_HILL || pct(30)) ? T_ROCK : T_TREE;
        else if (pct(1)) m->t[y][x] = T_BONES;
    }
    P.x = 25; P.y = 12;
    for (int y = 11; y <= 13; y++) for (int x = 24; x <= 26; x++) m->t[y][x] = (u8)base;

    /* A wild map always has four cleared routes to its edges. They are made
     * before placing creatures, and later spawns are forbidden on them. */
    wild_path(m, P.x, P.y, P.x, 0, base);
    wild_path(m, P.x, P.y, P.x, m->h - 1, base);
    wild_path(m, P.x, P.y, 0, P.y, base);
    wild_path(m, P.x, P.y, m->w - 1, P.y, base);

    if (pct(35)) {
        int x, y;
        if (rand_free(&x, &y, 5, 14)) {
            wild_path(m, P.x, P.y, x, y, base);
            m->t[y][x] = T_SHRINE;
        }
    }
    int danger = P.lvl + rnd(2);
    if (!ambush && pct(10)) {
        int x, y;
        if (rand_free(&x, &y, 5, 9)) {
            spawn_npc(R_MERCH, x, y);
            wild_path(m, P.x, P.y, x, y, base);
            msg("Странствующий торговец машет вам. К нему есть тропа.");
        }
    } else {
        int ty = pick_monster(danger), n = rnd(3) + 1;
        msg(ambush ? "На вас напали врасплох!" : "Вы здесь не одни...");
        for (int i = 0; i < n; i++) {
            int x, y;
            if (rand_free(&x, &y, ambush ? 3 : 7, ambush ? 6 : 14)) spawn(i && pct(30) ? pick_monster(danger) : ty, x, y, ambush || pct(55));
        }
    }
}

static void enter_site(int si) {
    if (si < 0 || si >= nsite) return;
    /* Towns are safe enough for any age; dungeons and lairs are not. */
    if (sites[si].type != S_TOWN && infant_block("входить в подземелья")) return;
    ox = P.x; oy = P.y; cur = &loc; csite = si; cdepth = 1; sites[si].known = 1;
    if (sites[si].type == S_TOWN) { lk = LK_TOWN; gen_town(si); msg("Вы проходите через ворота: %s.", sites[si].name); }
    else { lk = LK_DUNG; gen_dungeon(si, 1, 0); msg("Вы спускаетесь: %s...", sites[si].name); }
}
static void leave_local(void) {
    cur = &ow; lk = LK_OW; P.x = ox; P.y = oy; clear_ents();
    msg("Вы возвращаетесь в открытые земли.");
}

/* ================= FOV ================= */
static int los(Map *m, int x0, int y0, int x1, int y1) {
    int dx = abs(x1 - x0), dy = abs(y1 - y0), sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1, e = dx - dy;
    if (x0 == x1 && y0 == y1) return 1;
    for (;;) {
        int e2 = 2 * e;
        if (e2 > -dy) { e -= dy; x0 += sx; }
        if (e2 < dx) { e += dx; y0 += sy; }
        if (x0 == x1 && y0 == y1) return 1;
        if (TI[m->t[y0][x0]].opaque) return 0;
    }
}
static int vision(void) {
    int r = lk == LK_OW ? 12 : lk == LK_DUNG ? 8 : 11;
    if (has(TR_KEEN)) r += 3;
    if (has(TR_NEAR)) r -= 3;
    return r < 3 ? 3 : r;
}
static void fov(void) {
    Map *m = cur; fast_fill(m->vis, 0, sizeof m->vis); int r = vision();
    for (int y = P.y - r; y <= P.y + r; y++) for (int x = P.x - r; x <= P.x + r; x++) {
        if (x < 0 || y < 0 || x >= m->w || y >= m->h) continue;
        int dx = x - P.x, dy = y - P.y;
        if (dx * dx + dy * dy > r * r + r || !los(m, P.x, P.y, x, y)) continue;
        m->vis[y][x] = 1; m->seen[y][x] = 1;
        if (lk == LK_OW && sg[y][x]) {
            Site *s = &sites[sg[y][x] - 1];
            if (s->type == S_TOWN || dx * dx + dy * dy <= 36) s->known = 1;
        }
    }
}

/* ================= CHARACTER ================= */
static void prac(int k) {
    if (++pr[k] >= 8 * (P.sk[k] + 1) && P.sk[k] < 8) { pr[k] = 0; P.sk[k]++; msg("Навык «%s» повышен до %d!", SKN[k], P.sk[k]); }
}
static int infant_block(const char *action) {
    if (!early_child()) return 0;
    msg("Тебе меньше %d лет: %s пока нельзя.", INFANT_AGE, action);
    return 1;
}
static int learning_skill(void) {
    /* Infants can learn care, survival and speech, not combat or magic.
     * After 3 the chosen path shapes the pool; aptitudes are drawn twice
     * as often inside it. */
    static const int basic[] = {SK_SURV, SK_MED, SK_SPEECH};
    static const int books[] = {SK_SURV, SK_MED, SK_SPEECH, SK_MAGIC};
    static const int train[] = {SK_MELEE, SK_ARCH, SK_STEALTH, SK_CRAFT};
    if (early_child()) return basic[rnd(3)];
    if (P.path == PATH_SCHOOL) {
        for (int t = 0; t < 3; t++) { int k = rnd(NSK); if (is_apt(k)) return k; }
        return rnd(NSK);
    }
    const int *pool = P.path == PATH_BOOKS ? books : train;
    for (int t = 0; t < 3; t++) { int k = pool[rnd(4)]; if (is_apt(k)) return k; }
    return pool[rnd(4)];
}
static void infect(int d) {
    if (P.dis[d] > 0) return;
    if (has(TR_SURV) && !pct(30)) return;
    if (has(TR_SICK) || pct(100)) { P.dis[d] = range(1500, 3500); msg("Вы подхватили болезнь: %s!", DIS[d].n); }
}
static int hurt(int d, const char *c) {
    if (d <= 0 || dead) return 0;
    if (has(TR_LUCKY) && pct(8)) { msg("Удача отводит удар!"); return 0; }
    if (P.ward > 0) d = imax(1, d / 2);
    P.hp -= d;
    if (P.hp <= 0) { dead = 1; snprintf(cause, sizeof cause, "%s", c); }
    return d;
}
static int add_kin_kind(const char *rel, int age, int fate, int kind, int parent, int parent2) {
    if (nfam >= FAM_MAX) return -1;
    int i = nfam++;
    Kin *k = &fam[i];
    memset(k, 0, sizeof *k);
    snprintf(k->rel, sizeof k->rel, "%s", rel);
    gen_name(k->name);
    k->age = age; k->fate = fate; k->kind = kind;
    k->parent = parent; k->parent2 = parent2;
    return i;
}
static int add_kin(const char *rel, int age, int fate) {
    return add_kin_kind(rel, age, fate, KIN_OTHER, -1, -1);
}
static int rfate(int age) {
    int r = rnd(100);
    int f = r < 45 ? F_ALIVE : r < 58 ? F_PLAGUE : r < 68 ? F_BANDITS :
            r < 76 ? F_WAR : r < 86 ? F_MISSING : r < 92 ? F_RENEGED : r < 96 ? F_DUNGEON : F_OLD;
    if (f == F_OLD && age < 55) f = F_ALIVE;
    return f;
}
static int parent_fate(int mother, int age) {
    /* Both parents have independent, possibly tragic or absent backgrounds. */
    if (mother && pct(14)) return F_CHILDBIRTH;
    if (!mother && pct(16)) return F_LEFT;
    return rfate(age);
}
static int living_relative_caregiver(void) {
    int candidates[FAM_MAX], count = 0;
    for (int i = 0; i < nfam; i++) {
        int kind = fam[i].kind;
        if ((kind == KIN_SIBLING || kind == KIN_GRANDPARENT || kind == KIN_AUNT_UNCLE ||
             kind == KIN_COUSIN || kind == KIN_OTHER) &&
            fam[i].age >= 18 && fam[i].fate == F_ALIVE) candidates[count++] = i;
    }
    return count ? candidates[rnd(count)] : -1;
}
static void gen_family(void) {
    nfam = 0;
    hero_mother = hero_father = caregiver_idx = -1;
    upbringing = UP_ORPHANAGE;
    /* Parents have independent fates, including death in childbirth or leaving. */
    int pa = range(28, 52);
    hero_mother = add_kin_kind("Мать", pa, parent_fate(1, pa), KIN_MOTHER, -1, -1);
    int fa = pa + range(0, 6);
    hero_father = add_kin_kind("Отец", fa, parent_fate(0, fa), KIN_FATHER, -1, -1);
    int sib = rnd(4);
    for (int i = 0; i < sib; i++) {
        int a = imax(0, P.age + range(-2, 4));
        add_kin_kind(rnd(2) ? "Брат" : "Сестра", a, rfate(a), KIN_SIBLING, hero_mother, hero_father);
    }
    /* Each side of the family gets a pair of grandparents. Their links make
     * a real ancestor tree rather than a flat list of random names. */
    if (pct(65)) {
        for (int side = 0; side < 2; side++) {
            int parent = side ? hero_father : hero_mother;
            int age1 = range(58, 78), age2 = range(58, 78);
            int gp1 = add_kin_kind("Бабушка", age1, rfate(age1), KIN_GRANDPARENT, -1, -1);
            int gp2 = add_kin_kind("Дед", age2, rfate(age2), KIN_GRANDPARENT, -1, -1);
            if (parent >= 0 && gp1 >= 0 && gp2 >= 0) {
                fam[parent].parent = gp1;
                fam[parent].parent2 = gp2;
            }
        }
    }
    int aunts[FAM_MAX], na = 0;
    if (pct(60)) {
        int count = range(1, 3);
        for (int j = 0; j < count; j++) {
            int parent = rnd(2) ? hero_father : hero_mother;
            int age = range(25, 55);
            int gp1 = parent >= 0 ? fam[parent].parent : -1;
            int gp2 = parent >= 0 ? fam[parent].parent2 : -1;
            int idx = add_kin_kind(rnd(2) ? "Тётя" : "Дядя", age, rfate(age), KIN_AUNT_UNCLE, gp1, gp2);
            if (idx >= 0) aunts[na++] = idx;
        }
    }
    if (na && pct(45)) {
        int count = rnd(4);
        for (int j = 0; j < count; j++) {
            int parent = aunts[rnd(na)];
            int age = imax(0, P.age + range(-2, 8));
            add_kin_kind(rnd(2) ? "Двоюродная сестра" : "Двоюродный брат", age, rfate(age), KIN_COUSIN, parent, -1);
        }
    }
    if (P.age >= 22 && pct(45)) add_kin("Супруг(а)", P.age + range(-4, 4), rfate(P.age));
    if (P.age >= 24 && pct(40)) {
        int n = range(1, 3);
        for (int i = 0; i < n; i++)
            add_kin_kind(rnd(2) ? "Сын" : "Дочь", range(1, imin(16, P.age - 17)), rfate(10), KIN_OTHER, -1, -1);
    }
    /* A living parent raises the child. Otherwise an adult relative or an orphanage does. */
    int mother_alive = hero_mother >= 0 && fam[hero_mother].fate == F_ALIVE;
    int father_alive = hero_father >= 0 && fam[hero_father].fate == F_ALIVE;
    if (mother_alive || father_alive) {
        upbringing = UP_PARENTS;
        caregiver_idx = mother_alive ? hero_mother : hero_father;
    } else {
        caregiver_idx = living_relative_caregiver();
        upbringing = caregiver_idx >= 0 ? UP_RELATIVES : UP_ORPHANAGE;
    }
    kin_idx = -1; int cand[FAM_MAX], nc = 0;
    for (int i = 0; i < nfam; i++) {
        if (fam[i].fate == F_PLAGUE && pct(50)) P.tr |= 1u << TR_SURV;
        if (fam[i].fate == F_ALIVE || fam[i].fate == F_MISSING) cand[nc++] = i;
    }
    if (nc) kin_idx = cand[rnd(nc)];
}
static void roll_char(void) {
    memset(&P, 0, sizeof P); memset(pr, 0, sizeof pr);
    ticks = 0; dead = 0; victory = 0; kin_done = 0;
    gen_name(P.name); P.race = rnd(6); P.origin = rnd((int)(sizeof ORG / sizeof ORG[0])); P.age = 0;
    for (int i = 0; i < 6; i++) {
        int d[4], mn = 7, sum = 0; for (int k = 0; k < 4; k++) { d[k] = dice(1, 6); sum += d[k]; if (d[k] < mn) mn = d[k]; }
        P.st[i] = sum - mn + RACE[P.race].m[i];
    }
    /* No skills at birth — only aptitudes that make some learning faster. */
    for (int i = 0; i < NSK; i++) P.sk[i] = 0;
    { int a1 = rnd(NSK), a2; do a2 = rnd(NSK); while (a2 == a1); P.apt = (1 << a1) | (1 << a2); }
    family_rich = pct(45);
    P.path = family_rich ? PATH_SCHOOL : (pct(50) ? PATH_BOOKS : PATH_TRAIN);
    parent_gift = 0;
    P.nab = pct(35) ? 2 : 1; P.ab[0] = rnd(NAB); if (P.nab == 2) { do P.ab[1] = rnd(NAB); while (P.ab[1] == P.ab[0]); }
    int g = range(1, 3), b = imin(3, imax(1, g + rnd(3) - 1));
    for (int i = 0; i < g; i++) { int t; do t = rnd(TR_FRAIL); while (has(t)); P.tr |= 1u << t; }
    for (int i = 0; i < b; i++) { int t; do t = TR_FRAIL + rnd(NTR - TR_FRAIL); while (has(t)); P.tr |= 1u << t; }
    if (has(TR_QUICK)) P.st[ST_DEX] += 2;
    if (has(TR_CLUMSY)) P.st[ST_DEX] -= 2;
    P.mhp = 14 + md(P.st[ST_CON]) * 2 + RACE[P.race].hp - (has(TR_FRAIL) ? 8 : 0); if (P.mhp < 6) P.mhp = 6;
    P.mmp = 3 + md(P.st[ST_INT]) + RACE[P.race].mp + (has(TR_ARCANE) ? 6 : 0) + P.sk[SK_MAGIC] * 2; if (P.mmp < 2) P.mmp = 2;
    P.mhp0 = P.mhp; P.mmp0 = P.mmp;
    P.mhp = child_val(P.mhp0, 2); P.mmp = child_val(P.mmp0, 1);
    for (int i = 0; i < ND; i++) if (pct(has(TR_SICK) ? 30 : 12)) P.dis[i] = 30000;
    P.hp = P.mhp; P.mp = P.mmp; P.food = 800; P.water = 700; P.energy = 900; P.lvl = 1;
    P.wpn = range(1, 5); P.arm = range(0, 2); P.gold = range(15, 60);
    /* One inventory slot at birth; the rest of life is found or bought. */
    P.ration = 1; P.flask = P.potion = P.bandage = P.arrow = P.wood = P.herb = 0;
    /* A secret number of years is allotted at birth. The simplified game
     * plays half of it; traits and future events can alter the secret total. */
    P.life_total = range(70, 101) + RACE_LIFE[P.race];
    if (has(TR_LONG_LIFE)) P.life_total += 12;
    if (has(TR_SHORT_LIFE)) P.life_total -= 12;
    if (P.life_total < 40) P.life_total = 40;
    P.life_mod = 0; P.next_milestone = INFANT_AGE;
    gen_family();
}
static int sheet_page, sheet_gen;
static const char *fate_text(int fate, int short_form) {
    int count = (int)(sizeof FATE / sizeof FATE[0]);
    if (fate < 0 || fate >= count) return "неизвестно";
    return short_form ? FATE_SHORT[fate] : FATE[fate];
}
static void kin_sheet_line(char *b, size_t n, int i, int short_form) {
    snprintf(b, n, "%.40s %.24s (%d): %.48s%s", fam[i].rel, fam[i].name, fam[i].age,
             fate_text(fam[i].fate, short_form), i == kin_idx ? "  <-- найти" : "");
}
static const char *RACE_COL[6] = {"\033[37m", "\033[92m", "\033[33m", "\033[93m", "\033[32m", "\033[95m"};

/* Center text inside a column without padding it over the adjacent column. */
static void sheet_center(int row, int left, int width, const char *color, const char *s) {
    int w = text_width(s);
    if (w <= 0) return;
    if (w > width) { ui_at(row, left, width, color, s); return; }
    ui_at(row, left + (width - w) / 2, w, color, s);
}
static void sheet_left(int top, int left, int width, int bottom) {
    for (int i = 0; i < PORTRAIT_ROWS; i++) {
        const char *line = PORTRAIT[P.race][i];
        if (!line) continue;
        /* The stored rows already share a 32-column canvas. Do not center
         * each row independently: that tears faces and horns apart. */
        int w = text_width(line);
        if (w > width) w = width;
        if (w > 0) ui_at(top + i, left, width, RACE_COL[P.race], line);
    }
    char b[128];
    int row = top + PORTRAIT_ROWS;
    if (row <= bottom) sheet_center(row++, left, width, "\033[1;97m", P.name);
    if (row <= bottom) sheet_center(row++, left, width, RACE_COL[P.race], RACE[P.race].n);
    if (row <= bottom) sheet_center(row++, left, width, "\033[36m", ORG[P.origin].n);
    if (row <= bottom) {
        snprintf(b, sizeof b, "Возраст %d, %s", P.age, age_stage());
        sheet_center(row++, left, width, "\033[37m", b);
    }
    if (row <= bottom) sheet_center(row, left, width, "\033[90m", "Остаток жизни: ?");
}
static void cycle_path(int dir) {
    int p = P.path;
    for (int i = 0; i < 3; i++) {
        p = (p + dir + 3) % 3;
        if (p == PATH_SCHOOL && !family_rich) continue; /* no money, no school */
        break;
    }
    P.path = p;
}
static void sheet_screen(void) {
    int pg = sheet_page, gen = sheet_gen;
    page();
    if (term_cols < 64 || term_rows < 24) {
        /* Compact fallback for small terminals: portrait + text. */
        printf("\033[1;93m%s\033[0m  %s, %s, возраст %d  [стр. %d/4]\n", P.name, RACE[P.race].n, ORG[P.origin].n, P.age, pg + 1);
        for (int i = 0; i < PORTRAIT_ROWS; i++) if (PORTRAIT[P.race][i]) printf("%s%s\033[0m\n", RACE_COL[P.race], PORTRAIT[P.race][i]);
        printf("  %s\n", RACE_D[P.race]);
        printf("  Этап: %s. Остаток жизни: неизвестен.\n", age_stage());
        if (pg == 0) {
            printf("  Прежде вы %s.\n\n  ", ORG[P.origin].d);
            for (int i = 0; i < 6; i++) printf("%s %2d   ", STN[i], P.st[i]);
            printf("\n\n  Здоровье %d/%d   Мана %d/%d   Уровень %d\n\n  Навыки:\n", P.hp, P.mhp, P.mp, P.mmp, P.lvl);
            for (int i = 0; i < NSK; i += 2) printf("    %s: %d   |   %s: %d\n", SKN[i], P.sk[i], SKN[i + 1], P.sk[i + 1]);
            printf("\n  Способности:\n");
            for (int i = 0; i < P.nab; i++) printf("    %s (%d маны) - %s\n", AB[P.ab[i]].n, AB[P.ab[i]].cost, AB[P.ab[i]].d);
        } else if (pg == 1) {
            printf("  Черты:\n");
            for (int i = 0; i < NTR; i++) if (has(i)) printf("    %c %s - %s\n", TRT[i].good ? '+' : '-', TRT[i].n, TRT[i].d);
            printf("\n  Недуги:\n"); int any = 0;
            for (int i = 0; i < ND; i++) if (P.dis[i] > 0) { any = 1; printf("    ! %s - %s%s\n", DIS[i].n, DIS[i].d, P.dis[i] > 20000 ? " (хронический)" : ""); }
            if (!any) printf("    нет\n");
        } else if (pg == 2) {
            printf("  Семья. Воспитание: %s.\n", upbringing_text());
            for (int i = 0; i < nfam; i++) {
                printf("    %.40s %.24s (%d): %.48s%s\n", fam[i].rel, fam[i].name, fam[i].age,
                       fate_text(fam[i].fate, 0), i == kin_idx ? "  <-- вы надеетесь найти" : "");
            }
        } else {
            printf("  Обучение. Путь: %s%s.\n", PATHN[P.path],
                   P.path == PATH_SCHOOL && !family_rich ? " (семье не по карману)" : "");
            printf("  Предрасположенности:");
            for (int i = 0; i < NSK; i++) if (is_apt(i)) printf(" %s", SKN[i]);
            printf(".\n");
            printf("  Семья: %s. Навыков на старте нет.\n", family_rich ? "зажиточная" : "небогатая");
        }
        printf("\n  %s\n", gen ? "[ПРОБЕЛ] дальше   [r] новый герой   [ENTER] начать" : "[ПРОБЕЛ] дальше   [любая другая клавиша] закрыть");
        fflush(stdout);
        return;
    }

    /* Keep every write inside ui_frame()'s inner rectangle. */
    int fw = imin(term_cols - 4, 90), fh = imin(term_rows - 2, 26);
    int fx = (term_cols - fw) / 2 + 1, fy = (term_rows - fh) / 2 + 1;
    int top = fy + 2, bottom = fy + fh - 3;
    int left = fx + 2, lw = PORTRAIT_COLS;
    int rx = left + lw + 3, rw = (fx + fw - 2) - rx; /* leave a space before the frame */
    ui_frame();
    char title[64]; snprintf(title, sizeof title, "- %s -", P.name);
    sheet_center(fy + 1, fx + 2, fw - 4, "\033[1;93m", title);
    char pg_s[24]; snprintf(pg_s, sizeof pg_s, "стр. %d/4", pg + 1);
    ui_at(fy + 1, fx + fw - 10, 8, "\033[90m", pg_s);
    for (int row = top; row <= bottom; row++) ui_at(row, rx - 2, 1, "\033[90m", "|");
    sheet_left(top, left, lw, bottom);

    char b[512], bb[16];
    int bw = imin(12, rw / 4); if (bw < 6) bw = 6;
    if (pg == 0) {
        ui_at(top, rx, rw, "\033[1;36m", "СОСТОЯНИЕ");
        bar(bb, P.hp, P.mhp, bw); snprintf(b, sizeof b, "Здоровье [%s] %d/%d", bb, P.hp, P.mhp);
        ui_at(top + 1, rx, rw, P.hp * 3 < P.mhp ? "\033[91m" : "\033[92m", b);
        bar(bb, P.mp, P.mmp, bw); snprintf(b, sizeof b, "Мана     [%s] %d/%d", bb, P.mp, P.mmp);
        ui_at(top + 2, rx, rw, "\033[94m", b);
        bar(bb, P.food, FOODMAX, bw); snprintf(b, sizeof b, "Еда      [%s] %s", bb, lvl3(P.food, 600, 300, 100, "сыт", "норма", "ГОЛОД", "ГОЛОД!"));
        ui_at(top + 3, rx, rw, "\033[37m", b);
        bar(bb, P.water, WATERMAX, bw); snprintf(b, sizeof b, "Вода     [%s] %s", bb, lvl3(P.water, 450, 250, 80, "утолена", "норма", "ЖАЖДА", "ЖАЖДА!"));
        ui_at(top + 4, rx, rw, "\033[37m", b);
        bar(bb, P.energy, ENMAX, bw); snprintf(b, sizeof b, "Силы     [%s] %s", bb, lvl3(P.energy, 600, 300, 100, "отдых", "норма", "УСТАЛ", "ИЗНУРЕН"));
        ui_at(top + 5, rx, rw, "\033[37m", b);
        if (gen) snprintf(b, sizeof b, "Новый герой. Мир ещё не создан.");
        else if (P.ward > 0) snprintf(b, sizeof b, "Возраст %d лет. Щит %d", P.age, P.ward);
        else snprintf(b, sizeof b, "Возраст %d лет. %s", P.age, age_stage());
        ui_at(top + 6, rx, rw, "\033[90m", b);

        ui_at(top + 7, rx, rw, "\033[1;36m", "ХАРАКТЕРИСТИКИ");
        int cw = rw / 3;
        for (int i = 0; i < 6; i += 3) {
            int row = top + 8 + i / 3;
            for (int j = 0; j < 3; j++) {
                snprintf(b, sizeof b, "%s %2d", STN[i + j], P.st[i + j]);
                ui_at(row, rx + j * cw, cw, "\033[37m", b);
            }
        }
        ui_at(top + 10, rx, rw, "\033[1;36m", "НАВЫКИ");
        cw = rw / 2;
        for (int i = 0; i < NSK; i += 2) {
            int row = top + 11 + i / 2;
            snprintf(b, sizeof b, "%s: %d", SKN[i], P.sk[i]); ui_at(row, rx, cw, "\033[37m", b);
            snprintf(b, sizeof b, "%s: %d", SKN[i + 1], P.sk[i + 1]); ui_at(row, rx + cw, rw - cw, "\033[37m", b);
        }
        ui_at(top + 15, rx, rw, "\033[1;36m", "СПОСОБНОСТИ (a)");
        for (int i = 0; i < P.nab && i < 2; i++) {
            snprintf(b, sizeof b, "%d) %s (%d)", i + 1, AB[P.ab[i]].n, AB[P.ab[i]].cost);
            ui_at(top + 16 + i, rx, rw, "\033[37m", b);
        }
        if (!P.nab) ui_at(top + 16, rx, rw, "\033[90m", "нет");
    } else if (pg == 1) {
        ui_at(top, rx, rw, "\033[1;36m", "ЧЕРТЫ");
        int row = top + 1, traits = 0;
        for (int i = 0; i < NTR && row <= top + 6; i++) if (has(i)) {
            snprintf(b, sizeof b, "%c %s - %s", TRT[i].good ? '+' : '-', TRT[i].n, TRT[i].d);
            ui_at(row++, rx, rw, TRT[i].good ? "\033[92m" : "\033[91m", b); traits++;
        }
        if (!traits) ui_at(top + 1, rx, rw, "\033[90m", "нет");
        ui_at(top + 7, rx, rw, "\033[1;36m", "НЕДУГИ");
        int diseases = 0, shown = 0;
        for (int i = 0; i < ND; i++) if (P.dis[i] > 0) diseases++;
        row = top + 8;
        for (int i = 0; i < ND && shown < 3; i++) if (P.dis[i] > 0) {
            snprintf(b, sizeof b, "! %s - %s%s", DIS[i].n, DIS[i].d, P.dis[i] > 20000 ? " (хронический)" : "");
            ui_at(row++, rx, rw, "\033[91m", b); shown++;
        }
        if (!diseases) ui_at(top + 8, rx, rw, "\033[92m", "нет - вы здоровы");
        else if (diseases > shown) { snprintf(b, sizeof b, "... ещё %d недуга(ов)", diseases - shown); ui_at(top + 11, rx, rw, "\033[90m", b); }
        ui_at(top + 13, rx, rw, "\033[1;36m", "СНАРЯЖЕНИЕ И ВЕЩИ");
        snprintf(b, sizeof b, "Оружие: %s (%dк%d)", WP[P.wpn].n, WP[P.wpn].dn, WP[P.wpn].ds); ui_at(top + 14, rx, rw, "\033[37m", b);
        snprintf(b, sizeof b, "Броня: %s (+%d)", ARM[P.arm].n, ARM[P.arm].v + has(TR_THICK)); ui_at(top + 15, rx, rw, "\033[37m", b);
        snprintf(b, sizeof b, "Зол %d Сам %d Па %d Фл %d", P.gold, P.gem, P.ration, P.flask); ui_at(top + 16, rx, rw, "\033[37m", b);
        snprintf(b, sizeof b, "Зе %d Би %d Ст %d Др %d Тр %d", P.potion, P.bandage, P.arrow, P.wood, P.herb); ui_at(top + 17, rx, rw, "\033[37m", b);
    } else if (pg == 2) {
        ui_at(top, rx, rw, "\033[1;36m", "СЕМЬЯ");
        for (int i = 0; i < nfam && i < 8; i++) {
            kin_sheet_line(b, sizeof b, i, 1);
            ui_at(top + 1 + i, rx, rw, i == kin_idx ? "\033[93m" : "\033[37m", b);
        }
        if (!nfam) ui_at(top + 1, rx, rw, "\033[90m", "нет");
        else if (nfam > 8) {
            if (gen) snprintf(b, sizeof b, "Ещё %d родственников.", nfam - 8);
            else snprintf(b, sizeof b, "Ещё %d родственников — древо в Esc → Семейное древо.", nfam - 8);
            ui_at(top + 9, rx, rw, "\033[90m", b);
        }
        snprintf(b, sizeof b, "Воспитание: %s.", upbringing == UP_PARENTS ? "родители" :
                 upbringing == UP_RELATIVES ? "родственники" : "приют");
        ui_at(top + 10, rx, rw, "\033[90m", b);
        ui_at(top + 12, rx, rw, "\033[1;36m", "ПУТЬ");
        if (quest && lair_i >= 0) {
            int dx = sites[lair_i].x - owx(), dy = sites[lair_i].y - owy();
            snprintf(b, sizeof b, "Логово зла X: %s, %d лиг", compass(dx, dy), imax(abs(dx), abs(dy)));
            ui_at(top + 13, rx, rw, "\033[95m", b);
        } else ui_at(top + 13, rx, rw, "\033[37m", "Старейшина расскажет о зле.");
        snprintf(b, sizeof b, "Побеждено врагов: %d. Прожито лет: %d.", kills, P.age);
        ui_at(top + 14, rx, rw, "\033[37m", b);
        ui_at(top + 15, rx, rw, "\033[90m", "Остаток жизни: неизвестен");
        ui_at(top + 16, rx, rw, "\033[90m", RACE_D[P.race]);
        ui_at(top + 17, rx, rw, "\033[37m", ORG[P.origin].d);
    } else {
        ui_at(top, rx, rw, "\033[1;36m", "ОБУЧЕНИЕ");
        for (int i = 0; i < 3; i++) {
            int avail = i != PATH_SCHOOL || family_rich;
            int sel = P.path == i;
            snprintf(b, sizeof b, "%c %s%s", sel ? '>' : ' ', PATHN[i],
                     avail ? "" : " — семье не по карману");
            ui_at(top + 1 + i, rx, rw, !avail ? "\033[90m" : sel ? "\033[93m" : "\033[37m", b);
        }
        ui_at(top + 5, rx, rw, "\033[1;36m", "ПРЕДРАСПОЛОЖЕННОСТИ");
        int row = top + 6;
        for (int i = 0; i < NSK; i++) if (is_apt(i)) {
            snprintf(b, sizeof b, "%s — учится быстрее", SKN[i]);
            ui_at(row++, rx, rw, "\033[96m", b);
        }
        ui_at(top + 9, rx, rw, "\033[1;36m", "СЕМЬЯ");
        snprintf(b, sizeof b, "Достаток: %s.", family_rich ? "зажиточный" : "небогатый");
        ui_at(top + 10, rx, rw, "\033[37m", b);
        ui_at(top + 12, rx, rw, "\033[90m", "Навыков на старте нет — только путь и склонности.");
        if (gen) ui_at(top + 14, rx, rw, "\033[93m", "w/s — выбрать путь учёбы");
        else ui_at(top + 14, rx, rw, "\033[90m", "Путь задан при создании героя.");
    }
    const char *footer;
    if (gen) footer = term_cols < 80 ? "[ПРОБЕЛ] дальше  [r] новый  [ENTER] начать" : "[ПРОБЕЛ] дальше   [r] новый герой   [ENTER] начать";
    else footer = term_cols < 80 ? "[ПРОБЕЛ] дальше   [Esc] закрыть" : "[ПРОБЕЛ] дальше   [любая другая клавиша] закрыть";
    sheet_center(fy + fh - 2, fx + 2, fw - 4, "\033[90m", footer);
    fflush(stdout);
}
static void sheet(int pg, int gen) {
    sheet_page = pg; sheet_gen = gen; screen_redraw = sheet_screen; sheet_screen();
}

/* ================= COMBAT ================= */
static void kill_ent(Ent *e) {
    const MInfo *m = &MI[e->type]; e->alive = 0; kills++;
    msg("Вы побеждаете: %s!", e->name);
    P.xp += m->xp + (e->boss ? 30 : 0);
    int g = rnd(m->xp + 2) + (e->boss ? 40 : 0); P.gold += g;
    if ((e->type == M_WOLF || e->type == M_RAT || e->type == M_SPIDER) && pct(40)) {
        if (take_ok(1)) { P.ration++; msg("Вы добываете мясо."); } else no_room();
    }
    if (pct(15)) { int a = range(2, 6); if (take_ok(a)) P.arrow += a; else no_room(); }
    if (pct(8)) { if (take_ok(1)) P.potion++; else no_room(); }
    if (e->boss) { P.gem += range(3, 6); if (take_ok(2)) P.potion += 2; else no_room(); }
    if (e->boss == 1) { sites[csite].cleared = 1; msg("Залы затихают. Это место очищено."); }
    if (e->boss == 2) victory = 1;
    while (P.xp >= P.lvl * 25) {
        P.xp -= P.lvl * 25; P.lvl++; int hg = 3 + imax(0, md(P.st[ST_CON])) + rnd(4);
        P.mhp0 += hg; P.mmp0 += 1 + rnd(2); rescale_child();
        P.hp = imin(P.mhp, P.hp + hg * 2);
        int s = rnd(6); P.st[s]++; int k = rnd(NSK); if (P.sk[k] < 8) P.sk[k]++;
        msg("УРОВЕНЬ %d! +%s, навык +%s", P.lvl, STN[s], SKN[k]);
    }
}
static void dmg_ent(Ent *e, int d) {
    e->hp -= d; e->awake = 1;
    if (e->hp <= 0) kill_ent(e);
}
static void player_attack(Ent *e) {
    if (infant_block("сражаться")) return;
    const MInfo *m = &MI[e->type];
    int pen = (has(TR_COWARD) && P.hp * 2 < P.mhp ? -2 : 0) + (P.dis[D_SHAKE] ? -3 : 0);
    int nat = rnd(20) + 1, roll = nat + P.sk[SK_MELEE] + md(P.st[ST_DEX]) + WP[P.wpn].hit + pen;
    int def = 10 + m->def + (e->boss ? 2 : 0);
    e->awake = 1;
    if (nat == 20 || (nat != 1 && roll >= def)) {
        int d = imax(1, dice(WP[P.wpn].dn, WP[P.wpn].ds) + md(P.st[ST_STR]) + P.sk[SK_MELEE] / 2 + (P.berserk > 0 ? 3 : 0));
        if (nat == 20) { d *= 2; msg("Критический удар: %s, урон %d!", e->name, d); } else msg("Вы бьете: %s, урон %d.", e->name, d);
        prac(SK_MELEE); dmg_ent(e, d);
    } else msg("Вы промахиваетесь: %s.", e->name);
}
static const char *Cn(Ent *e) {
    static char b[48]; snprintf(b, sizeof b, "%s", e->name); upper_first(b); return b;
}
static void mon_attack(Ent *e) {
    const MInfo *m = &MI[e->type]; int reps = (e->type == M_HYDRA || e->type == M_GIANT) ? 2 : 1;
    for (int r = 0; r < reps && !dead; r++) {
        int ac = 10 + ARM[P.arm].v + has(TR_THICK) + md(P.st[ST_DEX]);
        int roll = rnd(20) + 1 + m->ds / 3 + (e->boss ? 2 : 0);
        if (roll >= ac) {
            int d = dice(m->dn, m->ds) + (e->boss ? 2 : 0);
            char c[80]; snprintf(c, sizeof c, "побежден: %s", e->name);
            int actual = hurt(d, c);
            if (actual > 0) {
                msg("%s бьет вас: урон %d.", Cn(e), actual);
                if (!dead) {
                    if (e->type == M_SPIDER && pct(12)) infect(D_ROT);
                    if (e->type == M_RAT && pct(10)) infect(D_WASTE);
                    if (e->type == M_WRAITH && pct(20)) infect(D_MOON);
                    if (e->type == M_WOLF && pct(6)) infect(D_FEVER);
                    if (e->type == M_GOBLIN && pct(5)) infect(D_SHAKE);
                    if (e->type == M_HYDRA && pct(10)) infect(D_LUNG);
                }
            }
        } else msg("%s промахивается.", Cn(e));
    }
}
static int free_mon(int x, int y) {
    return x >= 0 && y >= 0 && x < cur->w && y < cur->h && TI[cur->t[y][x]].pass && ent_at(x, y) < 0 && !(x == P.x && y == P.y);
}
static void mon_turn(Ent *e) {
    if (!e->alive || !e->hostile || dead) return;
    int d = cheb(e->x, e->y, P.x, P.y), sn = cur->vis[e->y][e->x];
    if (!e->awake) { if (sn && d <= 9 && pct(30 - P.sk[SK_STEALTH] * 4)) e->awake = 1; else return; }
    if (d > 22) return;
    if (e->type == M_DRAGON && d >= 2 && d <= 7 && sn && pct(35)) {
        int dm = dice(3, 6), actual = hurt(dm, "огонь дракона");
        if (actual > 0) msg("%s дышит огнем! (%d)", Cn(e), actual);
        return;
    }
    if (e->type == M_LICH && sn && d <= 9) {
        if (pct(25)) {
            int dm = dice(2, 6); e->hp = imin(e->mhp, e->hp + dm / 2);
            int actual = hurt(dm, "проклятие лича");
            if (actual > 0) msg("%s высасывает жизнь! (%d)", Cn(e), actual);
            return;
        }
        if (pct(8)) {
            for (int k = 0; k < 8; k++) { int x = e->x + range(-1, 1), y = e->y + range(-1, 1); if (free_mon(x, y)) { spawn(M_SKEL, x, y, 1); msg("Лич поднимает скелета!"); return; } }
        }
    }
    if (e->type == M_BASILISK && sn && d <= 4 && pct(15)) {
        msg("Ваши руки дрожат от взгляда: %s.", e->name); infect(D_SHAKE); return;
    }
    if (e->type == M_BOGWITCH && sn && d <= 6 && pct(20)) {
        msg("%s произносит старое проклятие!", e->name); infect(D_FEVER); return;
    }
    if (d <= 1) { mon_attack(e); return; }
    int sx = sgn(P.x - e->x), sy = sgn(P.y - e->y);
    if (free_mon(e->x + sx, e->y + sy)) { e->x += sx; e->y += sy; }
    else if (sx && free_mon(e->x + sx, e->y)) e->x += sx;
    else if (sy && free_mon(e->x, e->y + sy)) e->y += sy;
    else { int a = range(-1, 1), b = range(-1, 1); if (free_mon(e->x + a, e->y + b)) { e->x += a; e->y += b; } }
}
static void mon_all(void) {
    fov(); for (int i = 0; i < MAXE; i++) mon_turn(&E[i]);
}
static int danger_near(void) {
    if (lk == LK_OW) return 0;
    for (int i = 0; i < MAXE; i++) if (E[i].alive && E[i].hostile && E[i].awake && cur->vis[E[i].y][E[i].x]) return 1;
    return 0;
}
static Ent *nearest_hostile(int range_) {
    Ent *b = 0; int bd = 999;
    for (int i = 0; i < MAXE; i++) {
        Ent *e = &E[i]; if (!e->alive || !e->hostile || !cur->vis[e->y][e->x]) continue;
        int d = cheb(e->x, e->y, P.x, P.y); if (d <= range_ && d < bd) { bd = d; b = e; }
    }
    return b;
}

/* ================= TIME / SURVIVAL ================= */
static void ow_events(void) {
    if (lk != LK_OW || dead) return;
    if (has(TR_CURSE) && pct(3)) {
        switch (rnd(4)) {
            case 0: if (P.gold > 5) { int l = rnd(imin(P.gold, 20)); P.gold -= l; msg("Ворон каркает и крадет %d золота.", l); } break;
            case 1: hurt(2, "проклятие"); msg("Невидимая сила сотрясает вас."); break;
            case 2: if (P.ration) { P.ration--; msg("Ваши припасы сгнили в пути."); } break;
            default: infect(D_MOON); break;
        }
        if (dead) return;
    }
    if (pct(10)) {
        /* Life on the road: resources, lessons, fortunes and small changes
         * to the secret lifespan all belong to the same event table. */
        switch (rnd(10)) {
            case 0: if (take_ok(1)) { P.ration++; msg("Странствующий путник делится припасами."); } else no_room(); break;
            case 1: { int k = learning_skill(); if (P.sk[k] < 8) { P.sk[k]++; msg("Опыт дороги улучшает навык: %s.", SKN[k]); } else msg("Вы вспоминаете старый урок."); break; }
            case 2: change_lifespan(2, "добрый знак на дороге"); break;
            case 3: change_lifespan(-2, "тяжёлая дорога"); break;
            case 4: P.xp += 12; msg("Старый камень хранит историю — вы чему-то учитесь."); break;
            case 5: P.food = imin(FOODMAX, P.food + 80); msg("Вы находите съедобные коренья."); break;
            case 6: P.water = imin(WATERMAX, P.water + 100); msg("Вы собираете чистую росу."); break;
            case 7: if (pct(35)) infect(D_FEVER); else msg("Вы благополучно проходите мимо болота."); break;
            case 8: P.gold += range(3, 12); msg("Вы находите немного монет у старой дороги."); break;
            default:
                if (P.age < CHILDHOOD_AGE) {
                    int k = learning_skill(); if (P.sk[k] < 8) { P.sk[k]++; msg("Детский опыт даёт новый навык: %s.", SKN[k]); }
                } else { P.hp = imin(P.mhp, P.hp + 3); msg("Вы набираетесь сил после тяжёлого дня."); }
                break;
        }
        return; /* an event consumes this overworld turn, even if it kills */
    }
    if (sg[P.y][P.x]) return;
    int t = ow.t[P.y][P.x], c = 6 + ((t == T_FOREST || t == T_SWAMP) ? 3 : 0) + danger_level() / 5;
    for (int i = 0; i < nsite; i++) if (sites[i].type == S_TOWN && cheb(P.x, P.y, sites[i].x, sites[i].y) < 6) c = 1;
    if (pct(c)) start_wild(0);
}

/* ticks is measured in game minutes. Sixty ticks are one hour, and one
 * such hour is one year of the hero's life. There is no sleep mode. */
static void tick(void) {
    static int fa, wa, ea;
    if (ticks == 0) { fa = wa = ea = 0; }
    ticks++;
    update_age();
    if (dead) return;
    int fr = 17, wr = 25, er = 20;
    if (has(TR_GLUT)) fr = 26;
    if (has(TR_IRON)) fr = 13;
    if (P.dis[D_WASTE]) fr *= 2;
    if (has(TR_DRY)) wr = 38;
    if (P.dis[D_LUNG]) er = 30;
    if (has(TR_FATIGUE)) er += 5;
    if (has(TR_ENDURANCE)) er -= 5;
    fa += fr; wa += wr; ea += er;
    while (fa >= 100) { fa -= 100; if (P.food > 0) { P.food--; if (P.food == 300) msg("Вы начинаете голодать."); if (P.food == 100) msg("Ваш запас еды почти исчерпан!"); } }
    while (wa >= 100) { wa -= 100; if (P.water > 0) { P.water--; if (P.water == 250) msg("Вы хотите пить."); if (P.water == 80) msg("Горло горит от жажды!"); } }
    while (ea >= 100) { ea -= 100; if (P.energy > 0) { P.energy--; if (P.energy == 200) msg("Вы изнурены."); } }
    if (dead) return;
    if (P.food <= 0 && ticks % 10 == 0) hurt(1, "голод");
    if (P.water <= 0 && ticks % 5 == 0) hurt(1, "обезвоживание");
    if (dead) return;
    int hr = 30; if (has(TR_FAST)) hr /= 2;
    if (ticks % hr == 0 && P.hp < P.mhp && P.food > 100 && P.water > 100 && !P.dis[D_ROT]) P.hp++;
    if (ticks % 12 == 0 && P.mp < P.mmp) P.mp++;
    for (int d = 0; d < ND; d++) if (P.dis[d] > 0) {
        if (d == D_FEVER && ticks % 40 == 0) {
            hurt(1, "болотная лихорадка");
            if (dead) return;
        }
        if (--P.dis[d] == 0) msg("Вы излечились: %s.", DIS[d].n);
    }
}
/* Game time flows only here: the wall clock (one real minute is one game
 * minute) and the T menu. Actions never advance time themselves. */
static int advance(int n) {
    for (int i = 0; i < n && !dead && !victory; i++) tick();
    if (!dead && P.energy <= 0) {
        msg("Вы падаете от изнеможения!");
        P.energy = ENMAX / 3; hurt(2, "изнеможение");
    }
    return 0;
}
/* Every world action answers with a monster turn — or, standing on the
 * world map, with the road-event roll the old cost>=10 pacing gave. */
static void action_turn(int cost) {
    if (dead || victory) return;
    if (P.berserk > 0) P.berserk--;
    if (P.ward > 0) P.ward--;
    if (lk == LK_OW) { if (cost >= 10 && !early_child()) ow_events(); return; }
    mon_all();
}
static void rest(void) {
    if (danger_near()) { msg("Нельзя отдыхать рядом с врагами."); return; }
    /* A short breather, not sleep and not a skipped night. */
    msg("Вы кратко переводите дух...");
    P.energy = imin(ENMAX, P.energy + 120);
    action_turn(1);
}
static void change_lifespan(int delta, const char *reason) {
    P.life_mod += delta;
    msg("Судьба слегка меняется: %s.", reason);
    update_age();
}
static void accelerate_years(int years, int learn) {
    if (years <= 0 || dead) return;
    if (danger_near()) { msg("Сначала победите или уйдите от врагов."); return; }
    int target = years;
    if (learn) {
        if (P.age >= CHILDHOOD_AGE) { msg("Детство уже позади — можно просто пропустить время."); return; }
        target = imin(target, CHILDHOOD_AGE - P.age);
    }
    if (target <= 0) return;
    int learned = 0;
    for (int y = 0; y < target && !dead; y++) {
        if (learn && P.age < CHILDHOOD_AGE) {
            int k = learning_skill(), chance = 25 + P.st[ST_INT] * 3 + P.age * 2
                + (P.path == PATH_SCHOOL ? 15 : 0) + (is_apt(k) ? 20 : 0);
            if (P.sk[k] < 8 && pct(chance)) { P.sk[k]++; learned++; msg("За год учёбы навык «%s» повышен.", SKN[k]); }
        }
        /* Survival is simulated, but monsters do not get free turns while
         * the hero is safely fast-forwarding time. */
        for (int m = 0; m < TICKS_PER_HOUR && !dead; m++) tick();
    }
    if (!dead) {
        msg("Время ускоряется на %d %s. Теперь тебе %d лет.", target,
            target == 1 ? "год" : target < 5 ? "года" : "лет", P.age);
        if (learn && learned == 0) msg("За это время вы больше наблюдали, чем учились.");
    }
    fov();
}
/* One real minute is one game minute: an hour of real life is a year of
 * the hero's life. The T menu is the only way to go faster. */
static time_t clock_t0;
static void sync_clock(void) {
    if (!clock_t0 || dead || victory || g_quit) return;
    time_t now = time(0);
    if (now <= clock_t0) return; /* the clock never runs backwards */
    u64 want = (u64)(now - clock_t0) / 60;
    if (want > (u64)ticks) advance((int)(want - ticks));
}
static int time_sel;
static void time_screen(void) {
    page();
    printf("\033[1;93mУСКОРЕНИЕ ВРЕМЕНИ\033[0m\n\n");
    printf("  Тебе %d лет. %s.\n", P.age, age_stage());
    printf("  1 год = 1 час реального времени. Точный срок жизни неизвестен.\n");
    printf("  Действия время не тратят; ускорение не отменяет голод и болезни.\n");
    if (early_child()) printf("  Вы пока ползёте: доступно только прямое движение и простое обучение.\n");
    printf("\n");
    int young = P.age < CHILDHOOD_AGE;
    const char *labels[4];
    labels[0] = early_child() ? "Ползти и учиться 1 год" : young ? "Учиться 1 год" : "Пропустить 1 год";
    labels[1] = "Пропустить 5 лет";
    labels[2] = young ? "Учиться до 16 лет" : P.age < 30 ? "Пропустить до 30 лет" : "Пропустить 10 лет";
    labels[3] = "Назад";
    for (int i = 0; i < 4; i++)
        printf("  %s %d. %s %s\n", i == time_sel ? ">" : " ", i + 1, labels[i], i == time_sel ? "<" : " ");
    printf("\n  Стрелки / w/s — выбор, Enter — подтвердить, Esc — назад.\n");
    fflush(stdout);
}
static void time_menu(void) {
    void (*prev)(void) = screen_redraw; time_sel = 0; screen_redraw = time_screen; time_screen();
    for (;;) {
        int k = wait_key(); if (g_quit) break;
        if (k == 27 || k == '0' || k == '4') break;
        if (k == KEY_UP || k == 'w' || k == '8') time_sel = (time_sel + 3) % 4;
        else if (k == KEY_DOWN || k == 's' || k == '2') time_sel = (time_sel + 1) % 4;
        else if (k >= '1' && k <= '4') time_sel = k - '1';
        if (k == '\r' || k == '\n' || k == ' ' || (k >= '1' && k <= '4')) {
            int young = P.age < CHILDHOOD_AGE;
            if (time_sel == 3) break;
            int years = time_sel == 0 ? 1 : time_sel == 1 ? 5 : young ? CHILDHOOD_AGE - P.age : P.age < 30 ? 30 - P.age : 10;
            int learn = young && (time_sel == 0 || time_sel == 2);
            accelerate_years(years, learn);
            break;
        }
        time_screen();
    }
    screen_redraw = prev;
}
static void eat(void) {
    if (!P.ration) { msg("У вас нет припасов."); return; }
    P.ration--; P.food = imin(FOODMAX, P.food + 400); msg("Вы съедаете порцию припасов."); action_turn(lk == LK_OW ? 10 : 1);
}
static int near_tile(int t) {
    for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
        int x = P.x + dx, y = P.y + dy; if (x < 0 || y < 0 || x >= cur->w || y >= cur->h) continue;
        if (cur->t[y][x] == t) return 1;
    }
    return 0;
}
static void drink(void) {
    int water = (lk == LK_OW && near_tile(T_WATER)) || (lk == LK_TOWN && near_tile(T_WELL));
    int swamp = lk == LK_OW && ow.t[P.y][P.x] == T_SWAMP;
    if (water) {
        P.water = WATERMAX; if (P.flask < 3) P.flask = 3; msg("Вы пьете вдоволь и наполняете фляги.");
        if (swamp && pct(30)) infect(D_FEVER);
    } else if (P.flask) { P.flask--; P.water = imin(WATERMAX, P.water + 400); msg("Вы пьете из фляги."); }
    else { msg("Пить нечего. Найдите воду или колодец."); return; }
    action_turn(lk == LK_OW ? 10 : 1);
}
static void forage(void) {
    if (infant_block("искать ресурсы")) return;
    if (lk == LK_TOWN || lk == LK_DUNG || lk == LK_HOUSE) { msg("Здесь нечего собирать."); return; }
    if (danger_near()) { msg("Не с врагами рядом!"); return; }
    int t = ow.t[owy()][owx()], was = lk;
    msg("Вы обыскиваете местность...");
    action_turn(20); if (dead || lk != was) return;
    int ch = 30 + P.sk[SK_SURV] * 8 + (has(TR_HERB) ? 15 : 0) + ((t == T_FOREST || t == T_SWAMP) ? 15 : 0) - ((t == T_DESERT || t == T_SNOW || t == T_MOUNT) ? 20 : 0);
    if (pct(ch)) {
        int r = rnd(10);
        if (r < 4) { P.food = imin(FOODMAX, P.food + 120); msg("Вы едите дикие ягоды и коренья."); }
        else if (r < 7) { if (take_ok(1)) { P.wood++; msg("Вы собираете хорошую древесину."); } else no_room(); }
        else if (r < 9) { if (take_ok(1)) { P.herb++; msg("Вы находите целебные травы!"); } else no_room(); }
        else { P.water = imin(WATERMAX, P.water + 100); msg("Вы собираете росу и пьете."); }
        prac(SK_SURV);
    } else msg("Вы не находите ничего полезного.");
}
static void loot_chest(void) {
    int d = imax(1, cdepth); int g = range(10, 40) * d; P.gold += g; msg("Сундук: %d золота!", g);
    if (pct(40)) { if (take_ok(1)) { P.potion++; msg("Целебное зелье!"); } else no_room(); }
    if (pct(30)) { int a = range(4, 10); if (take_ok(a)) { P.arrow += a; msg("Стрелы: %d.", a); } else no_room(); }
    if (pct(25)) { P.gem++; msg("Сверкающий самоцвет!"); }
    if (pct(22)) {
        int w = range(1, NWP - 1), s1 = WP[w].dn * (WP[w].ds + 1), s0 = WP[P.wpn].dn * (WP[P.wpn].ds + 1);
        if (s1 > s0) { P.wpn = w; msg("Вы берете оружие: %s!", WP[w].n); }
    }
    if (pct(22)) { int a = range(1, NARM - 1); if (ARM[a].v > ARM[P.arm].v) { P.arm = a; msg("Вы надеваете: %s!", ARM[a].n); } }
}

/* ================= ABILITIES / ITEMS ================= */
static int prompt(const char *s) { msg("%s", s); screen_redraw = draw; draw(); return getkey(); }
static void ability(void) {
    if (infant_block("использовать способности")) return;
    if (!P.nab) { msg("Вы не знаете способностей."); return; }
    char b[160]; snprintf(b, sizeof b, "Способность: 1) %s (%d)%s%s%s", AB[P.ab[0]].n, AB[P.ab[0]].cost,
        P.nab > 1 ? "  2) " : "", P.nab > 1 ? AB[P.ab[1]].n : "", "  ?");
    int k = prompt(b), i = k - '1';
    if (i < 0 || i >= P.nab) return;
    int a = P.ab[i];
    if (P.mp < AB[a].cost) { msg("Не хватает маны."); return; }
    int mg = md(P.st[ST_INT]) + P.sk[SK_MAGIC];
    Ent *t;
    if (P.sk[SK_MAGIC] == 0 && pct(10)) { P.mp -= AB[a].cost; msg("Заклинание рассеивается."); action_turn(1); return; }
    switch (a) {
    case A_FIRE:
        if (!(t = nearest_hostile(7))) { msg("Нет цели в поле зрения."); return; }
        { int d = imax(1, dice(2, 6) + mg); P.mp -= AB[a].cost; msg("Огонь обжигает: %s, урон %d!", t->name, d); prac(SK_MAGIC); dmg_ent(t, d); } break;
    case A_HEAL:
        { int h = imax(1, dice(2, 6) + md(P.st[ST_WIS]) + P.sk[SK_MAGIC]); P.mp -= AB[a].cost; P.hp = imin(P.mhp, P.hp + h); msg("Теплый свет лечит %d здоровья.", h); prac(SK_MAGIC); } break;
    case A_SHADOW:
        if (lk == LK_OW) { msg("Не на карте мира."); return; }
        { int ok = 0; for (int k2 = 0; k2 < 80 && !ok; k2++) { int x = P.x + range(-5, 5), y = P.y + range(-5, 5);
            if (cheb(x, y, P.x, P.y) >= 3 && x >= 0 && y >= 0 && x < cur->w && y < cur->h && free_mon(x, y)) { P.x = x; P.y = y; ok = 1; } }
          if (!ok) { msg("Некуда переместиться."); return; } P.mp -= AB[a].cost; msg("Вы шагаете сквозь тень."); } break;
    case A_BERSERK: P.mp -= AB[a].cost; P.berserk = 25; msg("Ярость пылает в ваших венах!"); break;
    case A_NOVA:
        { int n = 0; P.mp -= AB[a].cost;
          for (int j = 0; j < MAXE; j++) if (E[j].alive && E[j].hostile && cheb(E[j].x, E[j].y, P.x, P.y) <= 1) { n++; dmg_ent(&E[j], imax(1, dice(1, 8) + mg)); }
          msg(n ? "Мороз взрывается вокруг вас!" : "Мороз расцветает безвредно."); prac(SK_MAGIC); } break;
    case A_DRAIN:
        if (!(t = nearest_hostile(5))) { msg("Нет цели в поле зрения."); return; }
        { int d = imax(1, dice(1, 8) + mg), healing = imax(1, d / 2); P.mp -= AB[a].cost; P.hp = imin(P.mhp, P.hp + healing); msg("Вы похищаете %d жизни: %s.", d, t->name); prac(SK_MAGIC); dmg_ent(t, d); } break;
    case A_WARD:
        P.mp -= AB[a].cost; P.ward = 15; msg("Предки окружают вас невидимым щитом."); prac(SK_MAGIC); break;
    case A_FEAR: {
        int n = 0; P.mp -= AB[a].cost;
        for (int j = 0; j < MAXE; j++) if (E[j].alive && E[j].hostile && cur->vis[E[j].y][E[j].x] && cheb(E[j].x, E[j].y, P.x, P.y) <= 4) {
            int dx = sgn(E[j].x - P.x), dy = sgn(E[j].y - P.y);
            if (free_mon(E[j].x + dx, E[j].y + dy)) { E[j].x += dx; E[j].y += dy; n++; }
            E[j].awake = 0;
        }
        msg(n ? "Враги отступают от вашей воли!" : "Ваш страх падает на пустоту."); prac(SK_MAGIC); break;
    }
    case A_MEND: {
        int h = imax(1, dice(2, 6) + md(P.st[ST_WIS]) + P.sk[SK_MAGIC]), cured = 0;
        P.mp -= AB[a].cost; P.hp = imin(P.mhp, P.hp + h);
        for (int j = 0; j < ND; j++) if (P.dis[j] > 0) { P.dis[j] = 0; cured = j + 1; break; }
        if (cured) msg("Руна даёт %d здоровья и снимает недуг: %s.", h, DIS[cured - 1].n);
        else msg("Исцеляющая руна даёт %d здоровья.", h);
        prac(SK_MAGIC); break;
    }
    }
    action_turn(lk == LK_OW ? 10 : 1);
}
static void fire_arrow(void) {
    if (infant_block("стрелять из лука")) return;
    if (!P.arrow) { msg("Нет стрел."); return; }
    Ent *t = nearest_hostile(8); if (!t) { msg("Нет цели в поле зрения."); return; }
    P.arrow--;
    int nat = rnd(20) + 1, roll = nat + P.sk[SK_ARCH] + md(P.st[ST_DEX]) + (P.dis[D_SHAKE] ? -3 : 0);
    if (nat == 20 || (nat != 1 && roll >= 10 + MI[t->type].def + (t->boss ? 2 : 0))) {
        int d = dice(1, 6) + P.sk[SK_ARCH] / 2 + md(P.st[ST_DEX]) / 2 + 1; if (d < 1) d = 1;
        msg("Ваша стрела попадает: %s, урон %d.", t->name, d); prac(SK_ARCH); dmg_ent(t, d);
    } else msg("Ваша стрела не попадает: %s.", t->name);
    action_turn(1);
}
static void use_menu(void) {
    int k = prompt("Использовать: 1) зелье  2) бинт  3) трава  4) стрелы (2 дерева)");
    if (k == '1') {
        if (!P.potion) { msg("Нет зелий."); return; }
        P.potion--; int h = dice(3, 6) + 8; P.hp = imin(P.mhp, P.hp + h); msg("Вы выпиваете зелье: +%d здоровья.", h);
    } else if (k == '2') {
        if (!P.bandage) { msg("Нет бинтов."); return; }
        P.bandage--; int h = 5 + P.sk[SK_MED] * 2 + rnd(4); P.hp = imin(P.mhp, P.hp + h); msg("Вы перевязываете раны: +%d здоровья.", h); prac(SK_MED);
    } else if (k == '3') {
        if (!P.herb) { msg("Нет трав."); return; }
        P.herb--; int d = -1; for (int i = 0; i < ND; i++) if (P.dis[i] > 0) { d = i; break; }
        if (d < 0) { msg("Вы жуйте траву. Вы и так здоровы."); }
        else if (pct(40 + P.sk[SK_MED] * 12)) { P.dis[d] = 0; msg("Трава изгоняет болезнь: %s!", DIS[d].n); prac(SK_MED); }
        else { P.dis[d] = imax(1, P.dis[d] / 2); msg("Трава немного облегчает: %s.", DIS[d].n); }
    } else if (k == '4') {
        if (infant_block("делать стрелы")) return;
        if (P.wood < 2) { msg("Нужно 2 дерева."); return; }
        { int a = 4 + P.sk[SK_CRAFT] * 2 + rnd(3);
          if (!take_ok(a - 2)) { no_room(); return; }
          P.wood -= 2; P.arrow += a; msg("Вы делаете %d стрел.", a); prac(SK_CRAFT); }
    } else return;
    action_turn(lk == LK_OW ? 10 : 1);
}
static void inventory_screen(void) {
    page();
    if (term_cols >= 64 && term_rows >= 22) {
        int fw = imin(term_cols - 4, 90), fh = imin(term_rows - 2, 26);
        int fx = (term_cols - fw) / 2 + 1, fy = (term_rows - fh) / 2 + 1;
        int left = fx + 2, width = fw - 4, top = fy + 2;
        ui_frame();
        sheet_center(fy + 1, left, width, "\033[1;93m", "- Инвентарь -");
        char b[256];
        ui_at(top, left, width, "\033[1;36m", "СНАРЯЖЕНИЕ");
        snprintf(b, sizeof b, "Оружие: %s (%dк%d, точность %+d)", WP[P.wpn].n, WP[P.wpn].dn, WP[P.wpn].ds, WP[P.wpn].hit);
        ui_at(top + 1, left, width, "\033[37m", b);
        snprintf(b, sizeof b, "Броня:  %s (+%d)", ARM[P.arm].n, ARM[P.arm].v + has(TR_THICK));
        ui_at(top + 2, left, width, "\033[37m", b);
        ui_at(top + 4, left, width, "\033[1;36m", "ВЕЩИ");
        snprintf(b, sizeof b, "Золото %d   Самоцветы %d", P.gold, P.gem); ui_at(top + 5, left, width, "\033[37m", b);
        snprintf(b, sizeof b, "Припасы %d   Фляги с водой %d", P.ration, P.flask); ui_at(top + 6, left, width, "\033[37m", b);
        snprintf(b, sizeof b, "Целебные зелья %d   Бинты %d", P.potion, P.bandage); ui_at(top + 7, left, width, "\033[37m", b);
        snprintf(b, sizeof b, "Стрелы %d   Дерево %d   Травы %d", P.arrow, P.wood, P.herb); ui_at(top + 8, left, width, "\033[37m", b);
        ui_at(top + 10, left, width, "\033[90m", "x - использовать предмет / сделать стрелы");
        sheet_center(fy + fh - 2, left, width, "\033[90m", "[любая клавиша]");
        fflush(stdout);
        return;
    }
    printf("\033[1mИнвентарь\033[0m\n\n  Оружие: %s (%dк%d)\n  Броня:  %s (+%d)\n\n", WP[P.wpn].n, WP[P.wpn].dn, WP[P.wpn].ds, ARM[P.arm].n, ARM[P.arm].v + has(TR_THICK));
    printf("  Золото %d   Самоцветы %d\n  Припасы %d   Фляги с водой %d\n  Целебные зелья %d   Бинты %d\n  Стрелы %d   Дерево %d   Травы %d\n\n  [любая клавиша]\n",
           P.gold, P.gem, P.ration, P.flask, P.potion, P.bandage, P.arrow, P.wood, P.herb);
    fflush(stdout);
}
static void inventory(void) {
    screen_redraw = inventory_screen; inventory_screen(); wait_key(); screen_redraw = draw;
}

/* ================= DIALOGUE ================= */
static Ent *dialogue_ent;
static char dialogue_detail[512];
static int price(int base) {
    int p = base * (100 - (has(TR_SILVER) ? 20 : 0) - md(P.st[ST_CHA]) * 3 - P.sk[SK_SPEECH] * 2) / 100; return p < 1 ? 1 : p;
}
static void rumor(void) {
    int c[MAXS], n = 0;
    for (int i = 0; i < nsite; i++) if (sites[i].type == S_DUNG && !sites[i].known) c[n++] = i;
    if (!n) { snprintf(dialogue_detail, sizeof dialogue_detail, "\"Новых слухов нет, друг.\""); return; }
    Site *s = &sites[c[rnd(n)]]; s->known = 1;
    int dx = s->x - owx(), dy = s->y - owy();
    snprintf(dialogue_detail, sizeof dialogue_detail, "\"Говорят, есть %s: %d лиг, %s.\n  Богатая добыча... и богатые могилы.\"", s->name, imax(abs(dx), abs(dy)), compass(dx, dy));
}
static void talk_screen(void) {
    if (!dialogue_ent) return;
    page(); printf("\033[1m%s\033[0m, %s. У вас %d золота.\n\n", dialogue_ent->name, ROLEN[dialogue_ent->role], P.gold);
    switch (dialogue_ent->role) {
        case R_MERCH:
            printf("  1) Припас %dз   2) Фляга %dз   3) Зелье %dз\n  4) 10 стрел %dз   5) Бинт %dз   6) Продать самоцветы\n  7) Дерево %dз   8) Трава %dз   0) Уйти\n",
                   price(10), price(4), price(30), price(15), price(8), price(8), price(6)); break;
        case R_HEAL:
            printf("  1) Вылечить раны (%dз)   2) Излечить недуги (%dз)\n  3) Забота о долгожительстве (%dз)   0) Уйти\n", price(12), price(35), price(50)); break;
        case R_INN:
            printf("  1) Еда и вода (%dз)   2) Короткая передышка (%dз)   3) Слухи   0) Уйти\n", price(8), price(10)); break;
        case R_ELDER:
            printf("  1) Что тревожит землю?   2) Слухи о руинах   3) Совет о жизни   0) Уйти\n"); break;
        case R_MOM:
        case R_DAD:
            printf("  1) Посоветуй   2) Как живёт семья?   3) Угощение   0) Уйти\n"); break;
        case R_SMITH:
            printf("  1) Улучшить снаряжение (%dз)   2) Сделать стрелы: 2 дерева + %dз   0) Уйти\n", price(30), price(5)); break;
        case R_CHILD:
            printf("  1) Как учиться быстрее?   2) Что ты знаешь о мире?   0) Уйти\n"); break;
        case R_GUARD:
            printf("  1) Куда идти?   2) Слухи о руинах   0) Уйти\n"); break;
        default: break;
    }
    if (dialogue_detail[0]) printf("\n  %s\n\n  [любая клавиша]\n", dialogue_detail);
    fflush(stdout);
}
static void talk_show_detail(void) {
    if (!dialogue_detail[0]) return;
    talk_screen(); wait_key(); dialogue_detail[0] = 0;
}
static void talk(Ent *e) {
    int parent = e->role == R_MOM || e->role == R_DAD;
    if (!parent && infant_block("разговаривать")) { screen_redraw = draw; return; }
    dialogue_ent = e; dialogue_detail[0] = 0; screen_redraw = talk_screen;
    for (;;) {
        talk_screen(); int k = wait_key();
        if (g_quit || k == '0' || k == 27 || !k) { screen_redraw = draw; return; }
        switch (e->role) {
        case R_MERCH: {
            int cost = 0;
            if (k == '1') cost = price(10); else if (k == '2') cost = price(4);
            else if (k == '3') cost = price(30); else if (k == '4') cost = price(15);
            else if (k == '5') cost = price(8); else if (k == '7') cost = price(8);
            else if (k == '8') cost = price(6);
            if (k == '6') {
                if (P.gem) { P.gold += (25 + P.sk[SK_SPEECH] * 3) * P.gem; P.gem = 0; prac(SK_SPEECH); }
                else snprintf(dialogue_detail, sizeof dialogue_detail, "У вас нет самоцветов для продажи.");
            } else if (cost) {
                if (P.gold < cost) snprintf(dialogue_detail, sizeof dialogue_detail, "Не хватает золота.");
                else if (!take_ok(k == '4' ? 10 : 1))
                    snprintf(dialogue_detail, sizeof dialogue_detail, "Несёшь слишком много: в детстве вмещается лишь %d.", slots_max());
                else {
                    P.gold -= cost;
                    if (k == '1') P.ration++; else if (k == '2') P.flask++;
                    else if (k == '3') P.potion++; else if (k == '4') P.arrow += 10;
                    else if (k == '5') P.bandage++; else if (k == '7') P.wood++;
                    else if (k == '8') P.herb++;
                }
            }
            break;
        }
        case R_HEAL:
            if (k == '1') {
                if (P.gold >= price(12)) { P.gold -= price(12); P.hp = P.mhp; }
                else snprintf(dialogue_detail, sizeof dialogue_detail, "Не хватает золота.");
            } else if (k == '2') {
                if (P.gold >= price(35)) { P.gold -= price(35); for (int i = 0; i < ND; i++) P.dis[i] = 0; }
                else snprintf(dialogue_detail, sizeof dialogue_detail, "Не хватает золота.");
            } else if (k == '3') {
                if (P.gold >= price(50)) {
                    P.gold -= price(50); change_lifespan(3, "забота лекаря");
                    snprintf(dialogue_detail, sizeof dialogue_detail, "Лекарь заботливо следит за вашим здоровьем. Судьба стала немного благосклоннее.");
                } else snprintf(dialogue_detail, sizeof dialogue_detail, "Не хватает золота.");
            }
            break;
        case R_INN:
            if (k == '1' && P.gold >= price(8)) { P.gold -= price(8); P.food = FOODMAX; P.water = WATERMAX; }
            else if (k == '1') snprintf(dialogue_detail, sizeof dialogue_detail, "Не хватает золота.");
            else if (k == '2' && P.gold >= price(10)) {
                P.gold -= price(10); P.energy = imin(ENMAX, P.energy + 350); action_turn(1);
                snprintf(dialogue_detail, sizeof dialogue_detail, "Вы просто передохнули у очага. Время идёт обычным ходом.");
            } else if (k == '2') snprintf(dialogue_detail, sizeof dialogue_detail, "Не хватает золота.");
            else if (k == '3') rumor();
            break;
        case R_ELDER:
            if (k == '1') {
                if (lair_i >= 0) {
                    Site *l = &sites[lair_i]; int dx = l->x - owx(), dy = l->y - owy(); quest = 1; l->known = 1;
                    snprintf(dialogue_detail, sizeof dialogue_detail, "\"Ужас, %s, гнездится здесь: %s.\n  Отсюда: %d лиг, %s. Убейте его, и королевство воспоет ваше имя.\"", MI[l->bosstype].n, l->name, imax(abs(dx), abs(dy)), compass(dx, dy));
                } else snprintf(dialogue_detail, sizeof dialogue_detail, "\"Пока я не знаю, где прячется зло.\"");
            } else if (k == '2') rumor();
            else if (k == '3') {
                if (P.age < CHILDHOOD_AGE) {
                    int s = learning_skill(); if (P.sk[s] < 8) P.sk[s]++;
                    snprintf(dialogue_detail, sizeof dialogue_detail, "\"Не бойся учиться. Даже один год в детстве может изменить ваш путь.\"\n  Навык «%s» повышен.", SKN[s]);
                } else snprintf(dialogue_detail, sizeof dialogue_detail, "\"Жизнь не измеряется только годами. Выбирайте то, что останется после них.\"");
            }
            break;
        case R_MOM: case R_DAD:
            if (k == '1') {
                static const char *adv[] = {
                    "\"Учись, пока молодой: книги и тренировки сами себя не ждут.\"",
                    "\"Сердце близких — твоя сила. Спорь с ними реже, а помни чаще.\"",
                    "\"Ешь вовремя и не лезь, куда не просят. Город мал, а путь длин.\""
                };
                snprintf(dialogue_detail, sizeof dialogue_detail, "%s", adv[rnd(3)]);
            } else if (k == '2') {
                snprintf(dialogue_detail, sizeof dialogue_detail,
                         "Семья: %s. Родственников записано: %d. Воспитывали: %s.",
                         family_rich ? "зажиточная" : "небогатая", nfam, upbringing_text());
            } else if (k == '3') {
                if (parent_gift) snprintf(dialogue_detail, sizeof dialogue_detail, "\"Я уже дал тебе всё, что мог.\"");
                else if (!take_ok(1)) snprintf(dialogue_detail, sizeof dialogue_detail, "Несёшь слишком много: в детстве вмещается лишь %d.", slots_max());
                else { P.ration++; parent_gift = 1; snprintf(dialogue_detail, sizeof dialogue_detail, "\"Возьми пирог в дорогу. Хорошо учись.\""); }
            }
            break;
        case R_SMITH:
            if (k == '1') {
                int can_weapon = P.wpn < NWP - 1, can_armor = P.arm < NARM - 1;
                if (!can_weapon && !can_armor) snprintf(dialogue_detail, sizeof dialogue_detail, "Моё лучшее снаряжение уже с вами.");
                else if (P.gold < price(30)) snprintf(dialogue_detail, sizeof dialogue_detail, "Не хватает золота.");
                else {
                    P.gold -= price(30);
                    if (can_weapon) { P.wpn++; snprintf(dialogue_detail, sizeof dialogue_detail, "Кузнец улучшает оружие: %s.", WP[P.wpn].n); }
                    else { P.arm++; snprintf(dialogue_detail, sizeof dialogue_detail, "Кузнец улучшает броню: %s.", ARM[P.arm].n); }
                    prac(SK_CRAFT);
                }
            } else if (k == '2') {
                if (P.wood < 2) snprintf(dialogue_detail, sizeof dialogue_detail, "Нужно два дерева.");
                else if (P.gold < price(5)) snprintf(dialogue_detail, sizeof dialogue_detail, "Не хватает золота.");
                else if (!take_ok(6 + P.sk[SK_CRAFT] * 2 - 2)) snprintf(dialogue_detail, sizeof dialogue_detail, "Несёшь слишком много: в детстве вмещается лишь %d.", slots_max());
                else { P.wood -= 2; P.gold -= price(5); P.arrow += 6 + P.sk[SK_CRAFT] * 2; prac(SK_CRAFT); snprintf(dialogue_detail, sizeof dialogue_detail, "Кузнец делает для вас стрелы."); }
            }
            break;
        case R_CHILD:
            if (k == '1') {
                if (P.age < CHILDHOOD_AGE) {
                    int s = learning_skill(); if (P.sk[s] < 8) P.sk[s]++;
                    snprintf(dialogue_detail, sizeof dialogue_detail, "\"Смотри, слушай и пробуй! Вот что я знаю: навык «%s» стал лучше.\"", SKN[s]);
                } else snprintf(dialogue_detail, sizeof dialogue_detail, "\"Ты уже взрослый. Но учиться никогда не поздно.\"");
            } else if (k == '2') {
                static const char *tips[] = {
                    "\"Деревья в городе не закрывают дорогу. Ищи дверь дома.\"",
                    "\"Год — это час реального времени. Не торопись без еды и воды.\"",
                    "\"Спроси стража, где ближайшие руины.\"",
                    "\"Точный срок жизни никто не знает. Даже я.\""
                };
                snprintf(dialogue_detail, sizeof dialogue_detail, "%s", tips[rnd(4)]);
            }
            break;
        case R_GUARD:
            if (k == '1') {
                if (lair_i >= 0) {
                    Site *l = &sites[lair_i]; int dx = l->x - owx(), dy = l->y - owy();
                    snprintf(dialogue_detail, sizeof dialogue_detail, "\"Логово зла находится %s, примерно %d лиг.\"", compass(dx, dy), imax(abs(dx), abs(dy)));
                } else snprintf(dialogue_detail, sizeof dialogue_detail, "\"Иди по дороге и присматривайся к карте.\"");
            } else if (k == '2') rumor();
            break;
        case R_KIN:
            if (kin_idx >= 0 && !kin_done) {
                Kin *kk = &fam[kin_idx]; kin_done = 1;
                int s = rnd(6); P.st[s]++; int sk = rnd(NSK); if (P.sk[sk] < 8) P.sk[sk]++; P.gold += 40; P.hp = P.mhp;
                snprintf(dialogue_detail, sizeof dialogue_detail, "%s %s смотрит на вас и бросается в объятья.\n  \"%s\"\n\n  Вы снова вместе! +40 золота, полное лечение, +1 %s, +1 %s.", kk->rel, kk->name,
                         kk->fate == 4 ? "Мы думали, вы пропали навсегда! Я не переставал искать!" : "Я слышал, вы странствуете. Возьмите это и берегите себя.", STN[s], SKN[sk]);
            } else snprintf(dialogue_detail, sizeof dialogue_detail, "\"Пусть удача будет с вами, родной.\"");
            talk_show_detail(); screen_redraw = draw; return;
        default: {
            static const char *l[] = {
                "Серая Чума забрала половину моей улицы.",
                "Не ходите одни в лесу. Волки, и кое-что похуже.",
                "Драконы? Бабьи сказки. В основном.",
                "Наполняйте фляги у каждого колодца.",
                "В холмах курганы, полные золота.",
                "Если заблудились, вернитесь к городским воротам.",
                "Хороший кузнец ценит не только металл, но и терпение.",
                "Дети знают о дороге больше, чем взрослые думают.",
                "Не забывайте про еду, воду и короткий отдых.",
                "В старых руинах всегда есть что-то ценное."
            };
            char first[160]; snprintf(first, sizeof first, "\"%s\"", l[rnd(10)]); int extra = pct(30);
            if (extra) { rumor(); char second[512]; snprintf(second, sizeof second, "%s", dialogue_detail); snprintf(dialogue_detail, sizeof dialogue_detail, "%s\n\n  %.340s", first, second); }
            else snprintf(dialogue_detail, sizeof dialogue_detail, "%s", first);
            talk_show_detail(); screen_redraw = draw; return;
        }
        }
        talk_show_detail();
        if (dead || g_quit) { screen_redraw = draw; return; }
    }
}
static void talk_adj(void) {
    /* Trees are transparent for conversation. Walls still block it, but a
     * resident behind a tree or a short garden path can always be reached.
     * A baby only ever chats with the parents. */
    int infant = early_child();
    for (int dy = -3; dy <= 3; dy++) for (int dx = -3; dx <= 3; dx++) {
        int x = P.x + dx, y = P.y + dy;
        if (x < 0 || y < 0 || x >= cur->w || y >= cur->h) continue;
        int i = ent_at(x, y);
        if (i >= 0 && !E[i].hostile && los(cur, P.x, P.y, x, y)) {
            int parent = E[i].role == R_MOM || E[i].role == R_DAD;
            if (infant && !parent) continue;
            talk(&E[i]); return;
        }
    }
    if (infant) { infant_block("разговаривать"); return; }
    msg("Рядом не с кем поговорить.");
}

/* ================= RENDER ================= */
static char *ob; static size_t on, obcap; static int lc;
static int ob_room(size_t need) {
    if (need <= obcap) return 1;
    size_t cap = obcap ? obcap : 4096; while (cap < need) cap *= 2;
    char *p = realloc(ob, cap); if (!p) return 0; ob = p; obcap = cap; return 1;
}
static void ap(const char *f, ...) {
    va_list a, b; va_start(a, f); va_copy(b, a);
    int n = vsnprintf(NULL, 0, f, a); va_end(a);
    if (n >= 0 && ob_room(on + (size_t)n + 1)) { vsnprintf(ob + on, obcap - on, f, b); on += (size_t)n; }
    va_end(b);
}
static void cell(char ch, int col) {
    if (col != lc) { ap("\033[%dm", col); lc = col; }
    if (ob_room(on + 2)) ob[on++] = ch;
}
static void bar(char *b, int c, int m, int w) {
    int f = m > 0 ? c * w / m : 0; if (f < 0) f = 0; if (f > w) f = w;
    for (int i = 0; i < w; i++) b[i] = i < f ? '#' : '.';
    b[w] = 0;
}
static const char *lvl3(int v, int hi, int mid, int lo, const char *a, const char *b, const char *c, const char *d) {
    return v > hi ? a : v > mid ? b : v > lo ? c : d;
}
static int camera(int pos, int view, int total) {
    int start = pos - view / 2; if (start > total - view) start = total - view;
    return start < 0 ? 0 : start;
}
void draw(void) {
    static short eg[MH][MW]; static char pl[32][256]; static int last_cols, last_rows;
    if (term_cols < 20 || term_rows < 8) {
        page(); ui_center(term_rows / 2 + 1, 0, "\033[1;93m", "Увеличьте терминал");
        if (term_rows > 3) ui_center(term_rows / 2 + 2, 0, "\033[90m", "Рекомендуется 80x24");
        fflush(stdout); return;
    }
    int cols = term_cols - 1, side = term_cols >= 120 ? 34 : term_cols >= 100 ? 29 : term_cols >= 80 ? 22 : term_cols >= 65 ? 18 : 0;
    int messages = term_rows >= 30 ? 6 : term_rows >= 24 ? 4 : term_rows >= 12 ? 3 : 1;
    int map_h = term_rows - messages - 1, area = cols - (side ? side + 3 : 0);
    int view_w = imin(area, cur->w), view_h = imin(map_h, cur->h);
    int pad_x = (area - view_w) / 2, pad_y = (map_h - view_h) / 2;
    int cx = camera(P.x, view_w, cur->w), cy = camera(P.y, view_h, cur->h);
    on = 0; lc = -1; fast_fill(eg, 0xFF, sizeof eg);
    for (int i = 0; i < MAXE; i++) if (E[i].alive) eg[E[i].y][E[i].x] = (short)i;
    if (last_cols != term_cols || last_rows != term_rows) ap("\033[2J");
    last_cols = term_cols; last_rows = term_rows;
    ap("\033[H\033[1;93m%s\033[0m", fit(" R U N E W A S T E", imin(20, cols), 0));
    if (cols >= 46) {
        const char *hint = "[Esc] Меню  [b] Помощь"; int x = cols - text_width(hint) + 1;
        ap("\033[1;%dH\033[36m%s\033[0m", x, hint);
    } else if (cols >= 32) ap("\033[1;22H\033[36mEsc: меню\033[0m");
    ap("\033[K");

    char b1[16], b2[16]; int n = 0;
    for (int i = 0; i < 32; i++) pl[i][0] = 0;
    snprintf(pl[n++], 256, "\033[1m%s\033[0m", P.name);
    snprintf(pl[n++], 256, "%s Ур%d  Оп%d/%d", RACE[P.race].n, P.lvl, P.xp, P.lvl * 25);
    bar(b1, P.hp, P.mhp, 10); snprintf(pl[n++], 256, "\033[%dmЗД %d/%d %s\033[0m", P.hp * 3 < P.mhp ? 91 : 92, P.hp, P.mhp, b1);
    bar(b2, P.mp, P.mmp, 10); snprintf(pl[n++], 256, "\033[94mМП %d/%d %s\033[0m", P.mp, P.mmp, b2);
    snprintf(pl[n++], 256, "Еда:  %s", lvl3(P.food, 600, 300, 100, "сыт", "норма", "ГОЛОД", "ГОЛОД!"));
    snprintf(pl[n++], 256, "Вода: %s", lvl3(P.water, 450, 250, 80, "утолена", "норма", "ЖАЖДА", "ЖАЖДА!"));
    snprintf(pl[n++], 256, "Силы: %s", lvl3(P.energy, 600, 300, 100, "отдых", "норма", "УСТАЛ", "ИЗНУРЕН"));
    snprintf(pl[n++], 256, "%s", WP[P.wpn].n);
    snprintf(pl[n++], 256, "Броня: %s +%d", ARM[P.arm].n, ARM[P.arm].v + has(TR_THICK));
    snprintf(pl[n++], 256, "Зол %d  Сам %d", P.gold, P.gem);
    snprintf(pl[n++], 256, "Па%d Фл%d Зе%d Би%d", P.ration, P.flask, P.potion, P.bandage);
    snprintf(pl[n++], 256, "Ст%d Др%d Тр%d", P.arrow, P.wood, P.herb);
    snprintf(pl[n++], 256, "Возраст %d лет  %s", P.age, age_stage());
    if (lk == LK_OW) snprintf(pl[n++], 256, "%s (%d,%d)", TI[ow.t[P.y][P.x]].name, P.x, P.y);
    else if (lk == LK_DUNG) snprintf(pl[n++], 256, "%s Э%d", sites[csite].name, cdepth);
    else if (lk == LK_TOWN) snprintf(pl[n++], 256, "Город: %s", sites[csite].name);
    else if (lk == LK_HOUSE) {
        if (csite == 0 && chouse == FAM_HOUSE) snprintf(pl[n++], 256, "Семейный дом");
        else snprintf(pl[n++], 256, "Дом");
    }
    else snprintf(pl[n++], 256, "Пустошь: %s", TI[ow.t[oy][ox]].name);
    if (quest && lair_i >= 0 && n < map_h) {
        int dx = sites[lair_i].x - owx(), dy = sites[lair_i].y - owy();
        snprintf(pl[n++], 256, "\033[95mX: %s %d\033[0m", compass(dx, dy), imax(abs(dx), abs(dy)));
    }
    if (P.berserk > 0 && n < map_h) snprintf(pl[n++], 256, "\033[91mЯРОСТЬ %d\033[0m", P.berserk);
    if (P.ward > 0 && n < map_h) snprintf(pl[n++], 256, "\033[94mЩИТ %d\033[0m", P.ward);
    int nd = 0; for (int i = 0; i < ND; i++) if (P.dis[i] > 0) nd++;
    if (nd && n < map_h) {
        if (n + nd > map_h) snprintf(pl[n++], 256, "\033[91mНедуги: %d (c)\033[0m", nd);
        else for (int i = 0; i < ND && n < map_h; i++) if (P.dis[i] > 0) snprintf(pl[n++], 256, "\033[91m!%s\033[0m", DIS[i].n);
    }
    if (map_h >= 25 && n + 6 <= map_h) {
        pl[n++][0] = 0; snprintf(pl[n++], 256, "\033[1mКарта / управление\033[0m");
        snprintf(pl[n++], 256, "@ вы  H город  O руины"); snprintf(pl[n++], 256, "X логово  r войти");
        snprintf(pl[n++], 256, "v вещи  c герой  b помощь"); snprintf(pl[n++], 256, "Esc меню  Q выход");
    }

    for (int r = 0; r < map_h; r++) {
        ap("\033[%d;1H", r + 2); lc = -1;
        for (int c = 0; c < area; c++) {
            int mx = cx + c - pad_x, my = cy + r - pad_y;
            if (c < pad_x || c >= pad_x + view_w || r < pad_y || r >= pad_y + view_h || !cur->seen[my][mx]) { cell(' ', 37); continue; }
            int vis = cur->vis[my][mx], t = cur->t[my][mx]; char ch = TI[t].ch; int col = TI[t].col;
            if (lk == LK_OW && sg[my][mx] && sites[sg[my][mx] - 1].known) {
                int st = sites[sg[my][mx] - 1].type; ch = "HOX"[st]; col = st == S_TOWN ? 93 : st == S_DUNG ? 91 : 95;
                if (st == S_DUNG && sites[sg[my][mx] - 1].cleared) col = 90;
            } else if (!vis) col = 90;
            if (vis && eg[my][mx] >= 0) {
                Ent *e = &E[eg[my][mx]];
                if (e->type == M_NPC) { ch = NPCCH[e->role]; col = 96; } else { ch = MI[e->type].ch; col = MI[e->type].col; }
            }
            if (mx == P.x && my == P.y) { ch = '@'; col = 97; }
            cell(ch, col);
        }
        if (side) {
            static const char *hint_lines[4] = {
                "7-9/4-6/1-3: ход", "5: ждать  T: время",
                "c: герой  v: вещи", "b: помощь  Esc: меню"
            };
            const char *panel = r < n ? pl[r] : "";
            if (show_hints && map_h >= 8 && r >= map_h - 4) panel = hint_lines[r - (map_h - 4)];
            ap("\033[0m | %s", fit(panel, side, 1));
        }
        ap("\033[0m\033[K");
    }
    for (int i = 0; i < messages; i++) {
        int index = 6 - messages + i;
        ap("\033[%d;1H\033[%dm%s\033[0m\033[K", map_h + 2 + i, index == 5 ? 97 : 90, fit(ML[index], cols, 1));
    }
    if (ob && on) fwrite(ob, 1, on, stdout);
    fflush(stdout);
}

/* ================= INPUT HANDLING ================= */
static void shrine(void) {
    switch (rnd(6)) {
        case 0: P.hp = P.mhp; P.mp = P.mmp; msg("Алтарь наполняет вас силой."); break;
        case 1: { int k = learning_skill(); if (P.sk[k] < 8) P.sk[k]++; msg("Алтарь оставляет в вас урок: %s +1.", SKN[k]); break; }
        case 2: P.gold += 25; if (take_ok(1)) { P.ration++; msg("Алтарь одаривает путника золотом и припасами."); } else no_room(); break;
        case 3: change_lifespan(4, "алтарь дарит надежду"); break;
        case 4: change_lifespan(-3, "алтарь требует жертвы"); break;
        default: msg("Алтарь молчит. Вы просто стоите в его свете."); break;
    }
}
static void mv(int dx, int dy) {
    int infant = early_child();
    if (!infant && P.dis[D_MOON] && pct(20)) { dx = range(-1, 1); dy = range(-1, 1); msg("Вы спотыкаетесь."); }
    if (infant && dx && dy) { msg("Пока вы ползёте, двигайтесь только прямо."); return; }
    /* A newborn does not wander the world map: from the doorstep the only
     * way forward is through the town gates. */
    if (infant && lk == LK_OW) {
        msg("Тебе меньше %d лет: по глобальной карте не ходим. Нажмите r, чтобы войти в город.", INFANT_AGE);
        return;
    }
    int nx = P.x + dx, ny = P.y + dy; Map *m = cur;
    if (nx < 0 || ny < 0 || nx >= m->w || ny >= m->h) {
        if (lk == LK_WILD || lk == LK_TOWN) {
            if (infant) { infant_block("покидать город"); return; }
            leave_local();
        } else msg("Здесь не пройти.");
        return;
    }
    int i = ent_at(nx, ny);
    if (i >= 0) {
        if (infant && (E[i].role == R_MOM || E[i].role == R_DAD)) { talk(&E[i]); return; }
        if (infant) { infant_block(E[i].hostile ? "сражаться" : "разговаривать"); return; }
        if (E[i].hostile) { player_attack(&E[i]); action_turn(1); }
        else talk(&E[i]);
        return;
    }
    int t = m->t[ny][nx];
    if (!TI[t].pass) { msg(t == T_WATER ? "Глубокая вода преграждает путь." : "Путь прегражден: %s.", TI[t].name); return; }
    if (infant && (t == T_SHRINE || t == T_CHEST || t == T_UP || t == T_DOWN)) {
        infant_block("взаимодействовать с этим объектом"); return;
    }
    if (!infant && t == T_SHRINE) { m->t[ny][nx] = T_GRASS; shrine(); }
    if (lk == LK_TOWN && t == T_DOOR) {
        int hi = house_of(nx, ny);
        if (hi >= 0) {
            enter_house(hi);
            if (csite == 0 && hi == FAM_HOUSE) msg("Вы входите в семейный дом.");
            else msg("Вы входите в дом.");
            return;
        }
    }
    if (lk == LK_HOUSE && t == T_DOOR && ny == m->h - 1) { exit_house(); msg("Вы выходите на улицу."); return; }
    P.x = nx; P.y = ny;
    if (infant) msg("Вы ползёте по земле.");
    if (lk == LK_OW) {
        if (!infant && t == T_MOUNT) { P.energy = imax(0, P.energy - 15); }
        if (!infant && t == T_SWAMP && pct(4 * (1 + has(TR_SICK) * 2))) infect(D_FEVER);
        int s = sg[ny][nx]; if (s) { sites[s - 1].known = 1; if (!infant) msg("Вы дошли: %s. Нажмите r, чтобы войти.", sites[s - 1].name); }
        action_turn(TI[t].cost);
    } else {
        if (!infant && t == T_CHEST) { loot_chest(); m->t[ny][nx] = T_FLOOR; }
        action_turn(1);
    }
}
static void stairs(int down) {
    /* Entering a site from the world map is not a stair, so infants may
     * walk through town gates; real dungeon stairs stay locked until 3. */
    if (lk == LK_OW) {
        if (down) { int s = sg[P.y][P.x]; if (s) enter_site(s - 1); else msg("Здесь некуда войти."); }
        else msg("Здесь нет лестницы вверх.");
        return;
    }
    if (lk == LK_HOUSE) { msg("Вы в доме. Выход — дверь на юг."); return; }
    if (infant_block(down ? "спускаться по лестнице" : "подниматься по лестнице")) return;
    if (down) {
        if (lk == LK_DUNG && cur->t[P.y][P.x] == T_DOWN) { cdepth++; gen_dungeon(csite, cdepth, 0); msg("Вы спускаетесь на этаж %d.", cdepth); }
        else msg("Здесь нет лестницы вниз.");
    } else {
        if (lk == LK_DUNG && cur->t[P.y][P.x] == T_UP) {
            if (cdepth == 1) leave_local(); else { cdepth--; gen_dungeon(csite, cdepth, 1); msg("Вы поднимаетесь на этаж %d.", cdepth); }
        } else msg("Здесь нет лестницы вверх.");
    }
}
static void help_screen(void) {
    page();
    printf("\033[1;93mRUNEWASTE v%s - управление\033[0m\n\n", GAME_VERSION);
    printf("  Движение: нумпад (правая рука)\n"
           "        7   8   9\n"
           "        4   5   6\n"
           "        1   2   3\n\n"
           "  7 - вверх-влево;  8 - вверх;  9 - вверх-вправо\n"
           "  4 - влево;        5 - ждать;  6 - вправо\n"
           "  1 - вниз-влево;   2 - вниз;   3 - вниз-вправо\n"
           "  Стрелки - запасной вариант. При выключенном NumLock нумпад\n"
           "  также отправляет Home/End/PgUp/PgDn для диагоналей.\n\n"
           "  Действия: левая рука\n"
           "  q пить | w вверх | e есть | r войти/вниз\n"
           "  t говорить | a способность | s ждать | d войти\n"
           "  f стрела | g собирать | z короткий отдых | x предметы\n"
           "  T время/учёба | c персонаж | v инвентарь\n"
           "  b помощь | Esc меню | Q выход\n\n"
           "  Старые псевдонимы: . ждать, >/< лестницы, U предметы, i вещи, ? помощь.\n"
           "  Время: 1 год = 1 час реального времени, T — ускорение.\n"
           "  До 3 лет можно ползти по четырём сторонам света и учиться\n"
           "  простым навыкам; бой, магия и продвинутые действия запрещены.\n"
           "  Еда, вода, отдых и ускорение времени остаются доступны.\n"
           "  Подсказки панели можно отключить в настройках.\n"
           "  Esc -> Семейное древо показывает вашу семью и предков.\n"
           "  Начало — в семейном доме: дверь на юг выведет на улицу.\n"
           "  В меню: стрелки или w/s - выбор, Enter - подтвердить; 1-5 - пункты паузы.\n\n"
           "  Найдите старейшину и победите босса в логове X.\n"
           "  [любая клавиша / Esc - назад]\n");
    fflush(stdout);
}
static void help(void) {
    void (*prev)(void) = screen_redraw; screen_redraw = help_screen; help_screen(); wait_key(); screen_redraw = prev;
}

/* ================= FAMILY TREE ================= */
#define TREE_MAX_LINES (FAM_MAX * 4 + 24)
static char tree_lines[TREE_MAX_LINES][512];
static int tree_nlines = -1, tree_top;

static void tree_add_line(const char *fmt, ...) {
    if (tree_nlines < 0 || tree_nlines >= TREE_MAX_LINES) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tree_lines[tree_nlines], sizeof tree_lines[tree_nlines], fmt, ap);
    va_end(ap);
    tree_nlines++;
}
static void tree_kin_description(char *b, size_t n, int i) {
    snprintf(b, n, "%.40s %.24s (%d): %.48s", fam[i].rel, fam[i].name, fam[i].age,
             fate_text(fam[i].fate, 0));
}
static void tree_add_ancestors(int idx, int depth, int last, unsigned *seen) {
    if (idx < 0 || idx >= nfam || seen[idx]) return;
    seen[idx] = 1;
    char indent[128] = {0}, description[192], line[512];
    for (int d = 0; d < depth && (int)strlen(indent) < 100; d++) strcat(indent, "  ");
    tree_kin_description(description, sizeof description, idx);
    snprintf(line, sizeof line, "%s%s%s", indent, last ? "└─ " : "├─ ", description);
    tree_add_line("%s", line);
    int parents[2] = {fam[idx].parent, fam[idx].parent2}, count = 0;
    for (int j = 0; j < 2; j++) {
        int p = parents[j];
        if (p < 0 || p >= nfam || seen[p]) continue;
        int duplicate = 0;
        for (int k = 0; k < count; k++) if (parents[k] == p) duplicate = 1;
        if (!duplicate) parents[count++] = p;
    }
    for (int j = 0; j < count; j++) tree_add_ancestors(parents[j], depth + 1, j == count - 1, seen);
}
static void build_family_tree(void) {
    tree_nlines = 0;
    unsigned seen[FAM_MAX] = {0};
    tree_add_line("● %s — герой (%d лет, %s)", P.name, P.age, age_stage());
    tree_add_line("  Родители и предки:");
    int parents[2] = {hero_mother, hero_father}, count = 0;
    for (int j = 0; j < 2; j++) {
        if (parents[j] >= 0 && parents[j] < nfam && !seen[parents[j]]) parents[count++] = parents[j];
    }
    for (int j = 0; j < count; j++) tree_add_ancestors(parents[j], 1, j == count - 1, seen);
    tree_add_line("  Братья, сёстры и другие родственники:");
    int remaining = 0;
    for (int i = 0; i < nfam; i++) if (!seen[i]) remaining++;
    if (!remaining) tree_add_line("    других родственников нет");
    int shown = 0;
    for (int i = 0; i < nfam; i++) {
        if (seen[i]) continue;
        shown++;
        tree_add_ancestors(i, 1, shown == remaining, seen);
    }
}
static const char *upbringing_text(void) {
    if (upbringing == UP_PARENTS) return "родители";
    if (upbringing == UP_RELATIVES) return "другие родственники";
    return "приют";
}
static int tree_visible_rows(void) {
    if (term_cols >= 64 && term_rows >= 22) {
        int fh = imin(term_rows - 2, 26);
        return fh > 6 ? fh - 6 : 1;
    }
    int rows = term_rows - 5;
    return rows > 0 ? rows : 1;
}
static void family_tree_screen(void) {
    if (tree_nlines < 0) build_family_tree();
    int visible = tree_visible_rows();
    int max_top = tree_nlines - visible;
    if (max_top < 0) max_top = 0;
    if (tree_top > max_top) tree_top = max_top;
    if (tree_top < 0) tree_top = 0;
    page();
    if (term_cols < 64 || term_rows < 22) {
        printf("\033[1;93mСЕМЕЙНОЕ ДРЕВО\033[0m\n");
        printf("Герой: %s, %d лет. Воспитание: %s.\n", P.name, P.age, upbringing_text());
        printf("Ветви показывают родителей и других родственников.\n");
        for (int i = 0; i < visible && tree_top + i < tree_nlines; i++)
            printf("%s\n", fit(tree_lines[tree_top + i], term_cols, 0));
        printf("\nEsc / q — назад, стрелы — прокрутка, PgUp/PgDn — страница.\n");
        fflush(stdout);
        return;
    }
    int fw = imin(term_cols - 4, 90), fh = imin(term_rows - 2, 26);
    int fx = (term_cols - fw) / 2 + 1, fy = (term_rows - fh) / 2 + 1;
    ui_frame();
    sheet_center(fy + 1, fx + 2, fw - 4, "\033[1;93m", "СЕМЕЙНОЕ ДРЕВО");
    char summary[256];
    snprintf(summary, sizeof summary, "%s, %d лет  |  Воспитание: %s  |  Родственников: %d",
             P.name, P.age, upbringing_text(), nfam);
    ui_at(fy + 2, fx + 2, fw - 4, "\033[90m", summary);
    ui_at(fy + 3, fx + 2, fw - 4, "\033[90m", "├─ / └─ — связи семьи; возраст и судьба указаны у каждого");
    int start = fy + 4, bottom = fy + fh - 3;
    visible = bottom - start + 1;
    if (visible < 1) visible = 1;
    max_top = tree_nlines - visible;
    if (max_top < 0) max_top = 0;
    if (tree_top > max_top) tree_top = max_top;
    for (int i = 0; i < visible && tree_top + i < tree_nlines; i++)
        ui_at(start + i, fx + 2, fw - 4, "\033[37m", tree_lines[tree_top + i]);
    char footer[128];
    int page_count = tree_nlines ? (tree_nlines + visible - 1) / visible : 1;
    int current_page = tree_top >= max_top ? page_count : tree_top / visible + 1;
    if (current_page < 1) current_page = 1;
    snprintf(footer, sizeof footer, "стр. %d/%d  |  Esc / q — назад  |  ↑/↓ и PgUp/PgDn — прокрутка",
             current_page, page_count);
    sheet_center(fy + fh - 2, fx + 2, fw - 4, "\033[90m", footer);
    fflush(stdout);
}
static void family_tree_menu(void) {
    void (*prev)(void) = screen_redraw;
    tree_top = 0; build_family_tree(); screen_redraw = family_tree_screen; family_tree_screen();
    for (;;) {
        int k = wait_key(); if (g_quit) break;
        int visible = tree_visible_rows(), max_top = tree_nlines - visible;
        if (max_top < 0) max_top = 0;
        if (k == 27 || k == '0' || k == 'q' || k == 'Q') break;
        else if (k == KEY_DOWN || k == 'j' || k == 's') tree_top = imin(max_top, tree_top + 1);
        else if (k == KEY_UP || k == 'k' || k == 'w') tree_top = imax(0, tree_top - 1);
        else if (k == KEY_PGDN || k == ' ') tree_top = imin(max_top, tree_top + visible);
        else if (k == KEY_PGUP) tree_top = imax(0, tree_top - visible);
        else if (k == KEY_HOME) tree_top = 0;
        else if (k == KEY_END) tree_top = max_top;
        family_tree_screen();
    }
    screen_redraw = prev;
}

/* ================= MENUS ================= */
static const char *castle_art[] = {
    "          .       *        .          *",
    "      .        _..._                 .",
    "             .'     '.      /\\",
    "            :  ( )    :    /  \\      /\\",
    "             '.___.'      /    \\    /  \\",
    "          |>>>|      _[]_      |>>>|",
    "         _|___|_    |____|    _|___|_",
    "        |  _  | /\\ | [] | /\\ |  _  |",
    "        | | | |/  \\|____|/  \\| | | |",
    "        | |_| |____| [] |____| |_| |",
    "        |_____|____|____|____|_____|"
};
static int menu_paused, menu_sel, settings_sel, settings_status;
static void ui_frame(void) {
    if (term_cols < 64 || term_rows < 22) return;
    int w = imin(term_cols - 4, 90), h = imin(term_rows - 2, 26);
    int x = (term_cols - w) / 2 + 1, y = (term_rows - h) / 2 + 1;
    char line[101]; line[0] = '+'; for (int i = 1; i < w - 1; i++) line[i] = '-'; line[w - 1] = '+'; line[w] = 0;
    ui_at(y, x, w, "\033[90m", line); ui_at(y + h - 1, x, w, "\033[90m", line);
    for (int r = y + 1; r < y + h - 1; r++) {
        ui_at(r, x, 1, "\033[90m", "|"); ui_at(r, x + w - 1, 1, "\033[90m", "|");
    }
}
static void ui_center_box(int row, int box, const char *color, const char *s) {
    if (box > term_cols - 2) box = term_cols - 2;
    if (box < 1) return;
    int w = text_width(s); if (w > box) { ui_center(row, box, color, s); return; }
    int pad = (box - w) / 2; char b[256]; if (pad > 200) pad = 200;
    memset(b, ' ', pad); snprintf(b + pad, sizeof b - pad, "%s", s);
    ui_center(row, box, color, b);
}
static void menu_screen(void) {
    page(); ui_frame();
    int art = term_cols >= 58 && term_rows >= 24, art_h = (int)(sizeof castle_art / sizeof castle_art[0]);
    int art_w = 0, art_min = 1000;
    for (int i = 0; i < art_h; i++) {
        int len = (int)strlen(castle_art[i]), lead = (int)strspn(castle_art[i], " ");
        while (len > lead && castle_art[i][len - 1] == ' ') len--;
        if (len > lead) { art_w = imax(art_w, len); art_min = imin(art_min, lead); }
    }
    int content = (art ? art_h + 2 : 0) + (menu_paused ? 10 : 9);
    int row = (term_rows - content) / 2 + 1; if (row < (art ? 3 : 1)) row = art ? 3 : 1;
    if (art) {
        int x = (term_cols - (art_w - art_min)) / 2 + 1 - art_min; if (x < 1) x = 1;
        for (int i = 0; i < art_h; i++) ui_at(row + i, x, art_w, "\033[33m", castle_art[i]);
        row += art_h + 1;
    }
    ui_center(row++, 0, "\033[1;93m", "R U N E W A S T E");
    { char ver[32]; snprintf(ver, sizeof ver, "v%s", GAME_VERSION); ui_center(row++, 0, "\033[90m", ver); }
    ui_center(row++, 0, "\033[36m", menu_paused ? "Пауза - мир подождет." : "Падшие королевства. Серая чума. Древнее зло.");
    if (term_rows >= 26) row++;
    const char *paused_labels[] = {"Продолжить", "Семейное древо", "Настройки", "Управление", "Выход"};
    const char *new_labels[] = {"Новая игра", "Настройки", "Управление", "Выход"};
    const char **labels = menu_paused ? paused_labels : new_labels;
    int label_count = menu_paused ? 5 : 4;
    for (int i = 0; i < label_count; i++) {
        char b[96]; snprintf(b, sizeof b, "%s %d. %s %s", i == menu_sel ? ">" : " ", i + 1, labels[i], i == menu_sel ? "<" : " ");
        ui_center_box(row + i, 28, i == menu_sel ? "\033[1;97;44m" : "\033[37m", b);
    }
    row += label_count;
    if (term_rows >= 26) row++;
    if (term_rows >= 18) ui_center(row, 0, "\033[90m", menu_paused ? "Стрелки / w/s / 1-5: выбор   Enter: выбрать   Esc: продолжить" : "Стрелки / w/s / 1-4: выбор   Enter: выбрать   Esc: выход");
    if (term_rows == 25 || term_rows >= 27) ui_center(row + 1, 0, "\033[90m", "Игра автоматически подстраивается под размер терминала.");
    fflush(stdout);
}
static void settings_screen(void) {
    page(); ui_frame();
    int content = 15, row = (term_rows - content) / 2 + 1; if (row < 2) row = 2;
    ui_center(row++, 0, "\033[1;93m", "[ /\\ ]  НАСТРОЙКИ  [ /\\ ]");
    row++;
    ui_center(row++, 0, "\033[36m", "Язык и интерфейс");
    row++;
    char option[96];
    snprintf(option, sizeof option, "%s 1. Язык: %s %s", settings_sel == 0 ? ">" : " ", language_names[language], settings_sel == 0 ? "<" : " ");
    ui_center_box(row++, 42, settings_sel == 0 ? "\033[1;97;44m" : "\033[37m", option);
    snprintf(option, sizeof option, "%s 2. Подсказки панели: %s %s", settings_sel == 1 ? ">" : " ", show_hints ? "включены" : "выключены", settings_sel == 1 ? "<" : " ");
    ui_center_box(row++, 42, settings_sel == 1 ? "\033[1;97;44m" : "\033[37m", option);
    ui_center_box(row++, 42, settings_sel == 2 ? "\033[1;97;44m" : "\033[37m", settings_sel == 2 ? "> 3. Назад <" : "  3. Назад  ");
    row++;
    ui_center(row++, 0, "\033[90m", "Подсказки можно скрыть, не теряя управление.");
    if (settings_status) {
        ui_center(row++, 0, settings_status > 0 ? "\033[92m" : "\033[91m", settings_status > 0 ? "Настройки сохранены." : "Не удалось сохранить настройки.");
    } else row++;
    if (term_rows >= 18) ui_center(row, 0, "\033[90m", "Enter: применить   Esc / 0: назад");
    fflush(stdout);
}
static void settings_menu(void) {
    void (*prev)(void) = screen_redraw; settings_sel = 0; settings_status = 0; screen_redraw = settings_screen; settings_screen();
    for (;;) {
        int k = wait_key(); if (g_quit) break;
        if (k == 27 || k == '0') break;
        if (k == '1') { settings_sel = 0; language = LANG_RU; settings_status = save_settings() ? 1 : -1; }
        else if (k == '2') { settings_sel = 1; show_hints = !show_hints; settings_status = save_settings() ? 1 : -1; }
        else if (k == '3') break;
        else if (k == KEY_UP || k == 'k' || k == 'w' || k == '8') settings_sel = (settings_sel + 2) % 3;
        else if (k == KEY_DOWN || k == 'j' || k == 's') settings_sel = (settings_sel + 1) % 3;
        else if (k == '\r' || k == '\n' || k == ' ') {
            if (settings_sel == 2) break;
            if (settings_sel == 0) language = LANG_RU;
            else show_hints = !show_hints;
            settings_status = save_settings() ? 1 : -1;
        }
        settings_screen();
    }
    screen_redraw = prev;
}
static int main_menu(int paused) {
    int count = paused ? 5 : 4;
    menu_paused = paused; menu_sel = 0; screen_redraw = menu_screen; menu_screen();
    for (;;) {
        int k = wait_key(); if (g_quit) return 0;
        if (k == KEY_UP || k == 'k' || k == 'w' || k == '8') menu_sel = (menu_sel + count - 1) % count;
        else if (k == KEY_DOWN || k == 'j' || k == 's') menu_sel = (menu_sel + 1) % count;
        else if (k == KEY_HOME) menu_sel = 0;
        else if (k == KEY_END) menu_sel = count - 1;
        else if (k >= '1' && k <= '1' + count - 1) menu_sel = k - '1';
        else if (k == 27) { if (paused) return 1; return 0; }
        if (k == '\r' || k == '\n' || k == ' ' || (k >= '1' && k <= '1' + count - 1)) {
            if (menu_sel == 0) return 1;
            if (paused) {
                if (menu_sel == 1) family_tree_menu();
                else if (menu_sel == 2) settings_menu();
                else if (menu_sel == 3) help();
                else if (menu_sel == 4) return 0;
            } else {
                if (menu_sel == 1) settings_menu();
                else if (menu_sel == 2) help();
                else if (menu_sel == 3) return 0;
            }
        }
        menu_screen();
    }
}
static void handle(int k) {
    switch (k) {
    /* Movement: numpad. With NumLock on the terminal sends digits; with it
     * off, the same keys arrive as arrows/Home/End/PgUp/PgDn. */
    case '7': case KEY_HOME: mv(-1, -1); break;
    case '8': case KEY_UP: mv(0, -1); break;
    case '9': case KEY_PGUP: mv(1, -1); break;
    case '4': case KEY_LEFT: mv(-1, 0); break;
    case '5': case KEY_KP5: action_turn(lk == LK_OW ? 10 : 1); break; /* wait */
    case '6': case KEY_RIGHT: mv(1, 0); break;
    case '1': case KEY_END: mv(-1, 1); break;
    case '2': case KEY_DOWN: mv(0, 1); break;
    case '3': case KEY_PGDN: mv(1, 1); break;
    /* Everything else is reachable with the left hand. Old punctuation,
     * U and i remain as aliases for players upgrading from the old build. */
    case 's': case '.': case KEY_DEL: action_turn(lk == LK_OW ? 10 : 1); break; /* wait */
    case 'z': rest(); break; case 'e': eat(); break; case 'q': drink(); break;
    case 'a': ability(); break; case 'f': fire_arrow(); break; case 'g': forage(); break;
    case 'T': time_menu(); break; /* accelerate childhood time / learn */
    case 'x': case 'U': use_menu(); break; case 't': talk_adj(); break;
    case 'r': case 'd': case '>': case '\r': case '\n': stairs(1); break; /* enter / down */
    case 'w': case '<': stairs(0); break;                                  /* up */
    case 'v': case 'i': inventory(); break;
    case 'b': case '?': help(); break;
    case 'c': { int pg = 0; for (;;) { sheet(pg, 0); int c = wait_key(); if (c == ' ') pg = (pg + 1) % 4; else break; } screen_redraw = draw; } break;
    case 27: case 'm': if (!main_menu(1)) g_quit = 1; screen_redraw = draw; break;
    case 'Q': { int answer = prompt("Выйти из игры? (y/д - да, n/н - нет)"); if (answer == 'y' || answer == 'Y') g_quit = 1; } break;
    default: break;
    }
}

/* ================= MAIN ================= */
static void ending_screen(void) {
    page();
    if (victory) printf("\033[1;93m*** ПОБЕДА ***\033[0m\n\n  %s уничтожает великое зло королевства.\n", P.name);
    else if (dead) printf("\033[1;91m*** ВЫ ПОГИБЛИ ***\033[0m\n\n  %s, %s, %s. Причина: %s.\n", P.name, RACE[P.race].n, ORG[P.origin].n, cause);
    else printf("\n  %s покидает дорогу. Пустоши ничего не помнят.\n", P.name);
    printf("\n  Прожито лет: %d. Уровень: %d. Побеждено врагов: %d.\n", P.age, P.lvl, kills);
    if (dead && nfam) printf("  Где-то ваша семья так и не узнает, что с вами случилось.\n");
    printf("\n  [любая клавиша]\n"); fflush(stdout);
}
static void ending(void) {
    screen_redraw = ending_screen; ending_screen(); wait_key(); screen_redraw = NULL;
}
int main(int argc, char **argv) {
    u64 seed = argc > 1 ? strtoull(argv[1], 0, 0) : (cpu_ticks() ^ (u64)time(0) ^ ((u64)getpid() << 20));
    seed_rng(seed); load_settings(); term_init();
    if (!main_menu(0)) return 0;
    roll_char(); { int pg = 0;
        for (;;) {
            sheet(pg, 1); int k = wait_key(); if (g_quit) return 0;
            if (k == 'r' || k == 'R') { roll_char(); pg = 0; }
            else if (k == ' ') pg = (pg + 1) % 4;
            else if (pg == 3 && (k == KEY_UP || k == 'w' || k == 'W' || k == '8')) cycle_path(-1);
            else if (pg == 3 && (k == KEY_DOWN || k == 's' || k == 'S' || k == '2')) cycle_path(1);
            else if (k == '\r' || k == '\n') break;
        } }
    gen_world();
    ox = sites[0].x; oy = sites[0].y; ticks = 0;
    csite = 0; cdepth = 1; sites[0].known = 1; lk = LK_TOWN;
    gen_town(0);
    enter_house(FAM_HOUSE); /* born in the family home */
    clock_t0 = time(0);
    msg("Вы в семейном доме города %s. Дверь на юг ведёт на улицу.", sites[0].name);
    msg("Найдите старейшину: он знает о зле, терзающем землю.");
    screen_redraw = draw;
    while (!dead && !victory && !g_quit) {
        sync_clock();
        fov(); draw();
        int k = getkey_t(1000); /* wake up each second for the clock */
        if (g_quit) break;
        if (k >= 0) handle(k);
    }
    fov(); draw(); ending();
    return 0;
}
