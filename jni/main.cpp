#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <stdint.h>
#include <stdio.h>
#include <math.h>

MYMODCFG(local.gangcar, GangCar, 1.0, user)

// ===================== AJUSTES (edite aqui) =====================
// ETAPA 1 = so detecta (seguidores a pe, carros por perto) e mostra mensagem
// ETAPA 2 = + manda os seguidores entrarem em carros (o seu, ou roubar outros)
// ETAPA 3 = + o carro roubado segue o seu carro
#define STAGE             2
#define SCAN_MS           1200
#define GRACE_MS          2500
#define STEAL_RADIUS      45.0f
#define ORDER_TIMEOUT_MS  9000
#define FOLLOW_RADIUS     12.0f
#define MAX_FOLLOWERS     8
#define MAX_CANDIDATES    16
// ================================================================

typedef int     (*GetPedRef_t)(void*);
typedef uint8_t (*IsAlive_t)(void* ped);
typedef uint8_t (*IsInPlayersGroup_t)(void* ped);
typedef uint8_t (*CanBeDriven_t)(void* veh);
typedef void    (*Help_t)(const char*, uint16_t*, bool, bool, bool, unsigned);
typedef void*   (*TaskNew_t)(unsigned);
typedef void*   (*EnterDriver_t)(void* self, void* veh);
typedef void*   (*EnterPassenger_t)(void* self, void* veh, int seat, bool carryOn);
typedef void    (*AddTask_t)(void* intelligence, void* task, bool);
typedef void    (*FollowCar_t)(void* car, void* target, float radius);

static GetPedRef_t        GetPedRef;
static IsAlive_t          IsAlive;
static IsInPlayersGroup_t IsInPlayersGroup;
static CanBeDriven_t      CanBeDriven;
static Help_t             SetHelpMessage;
static TaskNew_t          TaskNew;
static EnterDriver_t      EnterDriverCtor;
static EnterPassenger_t   EnterPassengerCtor;
static AddTask_t          AddTaskPrimaryMaybeInGroup;
static FollowCar_t        TellCarToFollowOtherCar;
static uint32_t*          g_timeMs   = nullptr;
static uint8_t**          g_pedPool  = nullptr;
static uint8_t**          g_vehPool  = nullptr;
static uint32_t           g_vtAuto   = 0;

static uint32_t g_lastScan   = 0;
static uint32_t g_driveSince = 0;
static uint32_t g_lastMsg    = 0;
static void*    g_lastPlayer = nullptr;

struct Rec
{
    bool     used;
    int      handle;
    uint32_t orderMs;
    uint8_t* veh;
    int      seat;
    uint8_t* black[4];
    int      nBlack;
};
static Rec g_rec[MAX_FOLLOWERS];

static Rec* GetRec(int handle, bool create)
{
    for(int i = 0; i < MAX_FOLLOWERS; ++i) if(g_rec[i].used && g_rec[i].handle == handle) return &g_rec[i];
    if(!create) return nullptr;
    for(int i = 0; i < MAX_FOLLOWERS; ++i)
        if(!g_rec[i].used)
        {
            g_rec[i].used = true; g_rec[i].handle = handle; g_rec[i].orderMs = 0;
            g_rec[i].veh = nullptr; g_rec[i].seat = -1; g_rec[i].nBlack = 0;
            return &g_rec[i];
        }
    return nullptr;
}
static bool Blacklisted(Rec* r, uint8_t* veh)
{
    for(int i = 0; i < r->nBlack; ++i) if(r->black[i] == veh) return true;
    return false;
}

static void Say(const char* txt)
{
    uint16_t wide[96];
    int i = 0;
    for(; txt[i] && i < 95; ++i) wide[i] = (uint16_t)(uint8_t)txt[i];
    wide[i] = 0;
    SetHelpMessage("GNGCR", wide, true, false, false, 3000);
}

static void GetPos(void* ent, float* out)
{
    uint8_t* e = (uint8_t*)ent;
    uint8_t* m = *(uint8_t**)(e + 0x14);
    const float* p = m ? (const float*)(m + 0x30) : (const float*)(e + 4);
    out[0] = p[0]; out[1] = p[1]; out[2] = p[2];
}

static inline bool IsAuto(uint8_t* veh) { return *(uint32_t*)veh == g_vtAuto; }
static inline void* DriverOf(uint8_t* veh) { return *(void**)(veh + 0x464); }
static inline void* PassengerOf(uint8_t* veh, int i) { return *(void**)(veh + 0x468 + 4 * i); }

struct Cand { uint8_t* veh; float d2; };

#if STAGE >= 2
static bool OrderDriver(uint8_t* ped, uint8_t* veh)
{
    void* intel = *(void**)(ped + 0x440);
    if(!intel) return false;
    void* t = TaskNew(0x80);
    if(!t) return false;
    EnterDriverCtor(t, veh);
    AddTaskPrimaryMaybeInGroup(intel, t, false);
    return true;
}
static bool OrderPassenger(uint8_t* ped, uint8_t* veh, int seat)
{
    void* intel = *(void**)(ped + 0x440);
    if(!intel) return false;
    void* t = TaskNew(0x80);
    if(!t) return false;
    EnterPassengerCtor(t, veh, seat, false);
    AddTaskPrimaryMaybeInGroup(intel, t, false);
    return true;
}
#endif

static int FreeSeat(uint8_t* veh, uint32_t now)
{
    unsigned reserved = 0;
    for(int i = 0; i < MAX_FOLLOWERS; ++i)
        if(g_rec[i].used && g_rec[i].veh == veh && g_rec[i].seat >= 0 && now - g_rec[i].orderMs < ORDER_TIMEOUT_MS)
            reserved |= 1u << g_rec[i].seat;
    for(int s = 0; s < 3; ++s)
    {
        if(PassengerOf(veh, s)) continue;
        if(reserved & (1u << s)) continue;
        return s;
    }
    return -1;
}
static bool DriverReserved(uint8_t* veh, uint32_t now)
{
    for(int i = 0; i < MAX_FOLLOWERS; ++i)
        if(g_rec[i].used && g_rec[i].veh == veh && g_rec[i].seat < 0 && now - g_rec[i].orderMs < ORDER_TIMEOUT_MS)
            return true;
    return false;
}

DECL_HOOKv(PlayerPed_ProcessControl, void* self)
{
    PlayerPed_ProcessControl(self);

    uint32_t now = *g_timeMs;
    if(self != g_lastPlayer || now < g_lastScan)
    {
        g_lastPlayer = self; g_lastScan = now; g_driveSince = 0;
        for(int i = 0; i < MAX_FOLLOWERS; ++i) g_rec[i].used = false;
        return;
    }
    if(now - g_lastScan < SCAN_MS) return;
    g_lastScan = now;

    uint8_t* ped = (uint8_t*)self;
    uint8_t* playerVeh = *(uint8_t**)(ped + 0x590);
    if(!playerVeh || DriverOf(playerVeh) != self || !IsAuto(playerVeh))
    {
        g_driveSince = 0;
        return;
    }
    if(g_driveSince == 0) { g_driveSince = now; return; }
    if(now - g_driveSince < GRACE_MS) return;

    uint8_t* pool = g_pedPool ? *g_pedPool : nullptr;
    uint8_t* vpool = g_vehPool ? *g_vehPool : nullptr;
    if(!pool || !vpool) return;
    uint8_t* pObjects = *(uint8_t**)(pool + 0);
    uint8_t* pFlags   = *(uint8_t**)(pool + 4);
    int pSize         = *(int*)(pool + 8);
    uint8_t* vObjects = *(uint8_t**)(vpool + 0);
    uint8_t* vFlags   = *(uint8_t**)(vpool + 4);
    int vSize         = *(int*)(vpool + 8);
    if(!pObjects || !pFlags || pSize <= 0 || !vObjects || !vFlags || vSize <= 0) return;
    if(pSize > 140) pSize = 140;
    if(vSize > 110) vSize = 110;

    float me[3];
    GetPos(self, me);

    // 1) seguidores (membros do seu grupo)
    uint8_t* fol[MAX_FOLLOWERS]; int nFol = 0;
    int inPlayerCar = 0, inOtherCar = 0, onFoot = 0;
    for(int i = 0; i < pSize && nFol < MAX_FOLLOWERS; ++i)
    {
        if(pFlags[i] & 0x80) continue;
        uint8_t* p = pObjects + (size_t)i * 0x7CC;
        if(p == ped) continue;
        if(!IsAlive(p)) continue;
        if(!IsInPlayersGroup(p)) continue;
        fol[nFol++] = p;
        uint8_t* pv = *(uint8_t**)(p + 0x590);
        if(pv == playerVeh) ++inPlayerCar;
        else if(pv) ++inOtherCar;
        else ++onFoot;
    }
    for(int r = 0; r < MAX_FOLLOWERS; ++r)
    {
        if(!g_rec[r].used) continue;
        bool still = false;
        for(int k = 0; k < nFol; ++k) if(GetPedRef(fol[k]) == g_rec[r].handle) still = true;
        if(!still) g_rec[r].used = false;
    }

    // 2) carros candidatos para roubar
    Cand cand[MAX_CANDIDATES]; int nCand = 0;
    for(int i = 0; i < vSize; ++i)
    {
        if(vFlags[i] & 0x80) continue;
        uint8_t* v = vObjects + (size_t)i * 0xA2C;
        if(v == playerVeh) continue;
        if(!IsAuto(v)) continue;
        if(!CanBeDriven(v)) continue;
        float p[3]; GetPos(v, p);
        float dx = p[0] - me[0], dy = p[1] - me[1], dz = p[2] - me[2];
        float d2 = dx * dx + dy * dy + dz * dz;
        if(d2 > STEAL_RADIUS * STEAL_RADIUS) continue;
        int pos;
        if(nCand < MAX_CANDIDATES) pos = nCand++;
        else if(d2 < cand[MAX_CANDIDATES - 1].d2) pos = MAX_CANDIDATES - 1;
        else continue;
        while(pos > 0 && cand[pos - 1].d2 > d2) { cand[pos] = cand[pos - 1]; --pos; }
        cand[pos].veh = v; cand[pos].d2 = d2;
    }

    char msg[96];
#if STAGE == 1
    if(onFoot > 0 && now - g_lastMsg > 3000)
    {
        snprintf(msg, sizeof(msg), "Seguidores: %d no carro, %d a pe, %d em outro. Carros perto: %d", inPlayerCar, onFoot, inOtherCar, nCand);
        Say(msg);
        g_lastMsg = now;
    }
#else
    uint8_t* claimed[MAX_FOLLOWERS]; int nClaimed = 0;
    for(int k = 0; k < nFol; ++k)
    {
        uint8_t* pv = *(uint8_t**)(fol[k] + 0x590);
        if(pv && pv != playerVeh && DriverOf(pv) == fol[k] && nClaimed < MAX_FOLLOWERS) claimed[nClaimed++] = pv;
    }
    for(int r = 0; r < MAX_FOLLOWERS; ++r)
        if(g_rec[r].used && g_rec[r].veh && g_rec[r].seat < 0 && now - g_rec[r].orderMs < ORDER_TIMEOUT_MS && nClaimed < MAX_FOLLOWERS)
        {
            bool dup = false;
            for(int c = 0; c < nClaimed; ++c) if(claimed[c] == g_rec[r].veh) dup = true;
            if(!dup) claimed[nClaimed++] = g_rec[r].veh;
        }

  #if STAGE >= 3
    for(int c = 0; c < nClaimed; ++c)
    {
        void* drv = DriverOf(claimed[c]);
        bool isFollower = false;
        for(int k = 0; k < nFol; ++k) if(fol[k] == drv) isFollower = true;
        if(isFollower) TellCarToFollowOtherCar(claimed[c], playerVeh, FOLLOW_RADIUS);
    }
  #endif

    // 3) quem esta a pe recebe uma ordem
    int ordered = 0;
    for(int k = 0; k < nFol; ++k)
    {
        uint8_t* f = fol[k];
        if(*(uint8_t**)(f + 0x590)) continue;
        Rec* rec = GetRec(GetPedRef(f), true);
        if(!rec) continue;
        if(rec->veh && now - rec->orderMs < ORDER_TIMEOUT_MS) continue;
        if(rec->veh)
        {
            if(rec->nBlack < 4) rec->black[rec->nBlack++] = rec->veh;
            rec->veh = nullptr;
        }

        // a) no seu carro, se tiver banco livre
        int seat = Blacklisted(rec, playerVeh) ? -1 : FreeSeat(playerVeh, now);
        if(seat >= 0)
        {
            if(OrderPassenger(f, playerVeh, seat)) { rec->veh = playerVeh; rec->seat = seat; rec->orderMs = now; ++ordered; }
            continue;
        }
        // b) num carro roubado por outro seguidor, se tiver banco
        bool done = false;
        for(int c = 0; c < nClaimed && !done; ++c)
        {
            uint8_t* cv = claimed[c];
            if(Blacklisted(rec, cv)) continue;
            int s = FreeSeat(cv, now);
            if(s < 0) continue;
            if(OrderPassenger(f, cv, s)) { rec->veh = cv; rec->seat = s; rec->orderMs = now; ++ordered; done = true; }
        }
        if(done) continue;
        // c) rouba o carro livre mais perto
        for(int c = 0; c < nCand && !done; ++c)
        {
            uint8_t* cv = cand[c].veh;
            if(Blacklisted(rec, cv)) continue;
            bool taken = false;
            for(int q = 0; q < nClaimed; ++q) if(claimed[q] == cv) taken = true;
            if(taken) continue;
            if(DriverReserved(cv, now)) continue;
            if(OrderDriver(f, cv))
            {
                rec->veh = cv; rec->seat = -1; rec->orderMs = now; ++ordered; done = true;
                if(nClaimed < MAX_FOLLOWERS) claimed[nClaimed++] = cv;
            }
        }
    }
    if(ordered > 0 && now - g_lastMsg > 3000)
    {
        snprintf(msg, sizeof(msg), "Gangue: %d seguidor(es) indo para carros.", ordered);
        Say(msg);
        g_lastMsg = now;
    }
#endif
}

extern "C" void OnModLoad()
{
    void* h = aml->GetLibHandle("libGTASA.so");
    if(!h) return;

    GetPedRef        = (GetPedRef_t)aml->GetSym(h, "_ZN6CPools9GetPedRefEP4CPed");
    IsAlive          = (IsAlive_t)aml->GetSym(h, "_ZNK4CPed7IsAliveEv");
    IsInPlayersGroup = (IsInPlayersGroup_t)aml->GetSym(h, "_ZN10CPedGroups16IsInPlayersGroupEPK4CPed");
    CanBeDriven      = (CanBeDriven_t)aml->GetSym(h, "_ZNK8CVehicle11CanBeDrivenEv");
    SetHelpMessage   = (Help_t)aml->GetSym(h, "_ZN4CHud14SetHelpMessageEPKcPtbbbj");
    g_timeMs         = (uint32_t*)aml->GetSym(h, "_ZN6CTimer22m_snTimeInMillisecondsE");
    g_pedPool        = (uint8_t**)aml->GetSym(h, "_ZN6CPools11ms_pPedPoolE");
    g_vehPool        = (uint8_t**)aml->GetSym(h, "_ZN6CPools15ms_pVehiclePoolE");
    uint32_t vt      = (uint32_t)aml->GetSym(h, "_ZTV11CAutomobile");
    void* pc         = (void*)aml->GetSym(h, "_ZN10CPlayerPed14ProcessControlEv");
    if(vt) g_vtAuto = vt + 8;
#if STAGE >= 2
    TaskNew            = (TaskNew_t)aml->GetSym(h, "_ZN5CTasknwEj");
    EnterDriverCtor    = (EnterDriver_t)aml->GetSym(h, "_ZN28CTaskComplexEnterCarAsDriverC1EP8CVehicle");
    EnterPassengerCtor = (EnterPassenger_t)aml->GetSym(h, "_ZN31CTaskComplexEnterCarAsPassengerC1EP8CVehicleib");
    AddTaskPrimaryMaybeInGroup = (AddTask_t)aml->GetSym(h, "_ZN16CPedIntelligence26AddTaskPrimaryMaybeInGroupEP5CTaskb");
    if(!TaskNew || !EnterDriverCtor || !EnterPassengerCtor || !AddTaskPrimaryMaybeInGroup) return;
#endif
#if STAGE >= 3
    TellCarToFollowOtherCar = (FollowCar_t)aml->GetSym(h, "_ZN6CCarAI23TellCarToFollowOtherCarEP8CVehicleS1_f");
    if(!TellCarToFollowOtherCar) return;
#endif
    if(!GetPedRef || !IsAlive || !IsInPlayersGroup || !CanBeDriven || !SetHelpMessage || !g_timeMs ||
       !g_pedPool || !g_vehPool || !g_vtAuto || !pc) return;

    HOOKSYM(PlayerPed_ProcessControl, h, "_ZN10CPlayerPed14ProcessControlEv");
}
