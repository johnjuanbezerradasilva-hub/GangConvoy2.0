#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <stdint.h>

MYMODCFG(local.squadcarsteal, SquadCarSteal, 1.0, user)

#define MAX_MEMBERS    7
#define SCAN_MS        500
#define WAIT_FULL_MS   2500
#define ORDER_CD_MS    5000
#define STEAL_RADIUS   45.0f
#define FOLLOW_SPEED   30.0f
#define STOP_DIST      18.0f
#define UPDATE_DIST    15.0f
#define DRIVE_STYLE    2

struct CVector { float x, y, z; };
typedef uint8_t (*Bool1_t)(void*);
typedef int     (*GetRef_t)(void*);
typedef void*   (*TaskNew_t)(unsigned);
typedef void*   (*EnterDrv_t)(void*, void*);
typedef void*   (*EnterPas_t)(void*, void*, int, bool);
typedef void*   (*LeaveCar_t)(void*, void*, int, int, bool, bool);
typedef void*   (*DrivePt_t)(void*, void*, const CVector*, float, int, int, float, int);
typedef void    (*AddTask_t)(void*, void*, bool);
typedef void    (*SetTask_t)(void*, void*, int, bool);

static Bool1_t IsAlive, InGroup;
static GetRef_t GetPedRef, GetVehRef;
static TaskNew_t TaskNew;
static EnterDrv_t EnterDrvC;
static EnterPas_t EnterPasC;
static LeaveCar_t LeaveCarC;
static DrivePt_t DrivePtC;
static AddTask_t AddTask;
static SetTask_t SetTask;
static uint32_t *g_timeMs = nullptr, g_vtAuto = 0;
static uint8_t **g_pedPool = nullptr, **g_vehPool = nullptr;

static void* g_lastPlayer = nullptr;
static uint32_t g_lastScan = 0, g_inCarSince = 0;
static bool g_allowLeave = true;

struct Track { int pedRef, targetVehRef; uint32_t stealMs, followMs, leaveMs; CVector lastDst; };
static Track g_tr[MAX_MEMBERS];

static void GetPos(void* e, float* o) {
    uint8_t* m = *(uint8_t**)((uint8_t*)e + 0x14);
    const float* p = m ? (const float*)(m + 0x30) : (const float*)((uint8_t*)e + 4);
    o[0] = p[0]; o[1] = p[1]; o[2] = p[2];
}
static inline void* Drv(uint8_t* v) { return *(void**)(v + 0x464); }
static inline void* Pas(uint8_t* v, int i) { return *(void**)(v + 0x468 + 4*i); }
static inline uint8_t* Veh(void* p) { return *(uint8_t**)((uint8_t*)p + 0x590); }
static inline uint8_t* Intel(void* p) { return *(uint8_t**)((uint8_t*)p + 0x440); }

static bool GiveGroup(void* p, void* t) {
    uint8_t* in = Intel(p); if(!in || !t) return false;
    AddTask(in, t, false); return true;
}
static bool GivePrimary(void* p, void* t) {
    uint8_t* in = Intel(p); if(!in || !t) return false;
    SetTask(in + 4, t, 3, false); return true;
}

static Track* FindTrack(int ref) {
    for(int i = 0; i < MAX_MEMBERS; ++i) if(g_tr[i].pedRef == ref) return &g_tr[i];
    for(int i = 0; i < MAX_MEMBERS; ++i) if(!g_tr[i].pedRef) {
        g_tr[i] = {ref, 0, 0, 0, 0, {0,0,0}}; return &g_tr[i];
    }
    g_tr[0] = {ref, 0, 0, 0, 0, {0,0,0}};
    return &g_tr[0];
}
static void ResetAll() {
    g_inCarSince = 0; g_allowLeave = true;
    for(int i = 0; i < MAX_MEMBERS; ++i) g_tr[i] = {0, 0, 0, 0, 0, {0,0,0}};
}
static bool IsReservedVeh(int vRef, uint32_t now) {
    for(int i = 0; i < MAX_MEMBERS; ++i)
        if(g_tr[i].pedRef && g_tr[i].targetVehRef == vRef && now - g_tr[i].stealMs < ORDER_CD_MS) return true;
    return false;
}

static uint8_t* FindNearestCarToSteal(const float* refPos, uint8_t* pVeh, uint32_t now) {
    uint8_t* vp = g_vehPool ? *g_vehPool : nullptr; if(!vp) return nullptr;
    uint8_t* obj = *(uint8_t**)vp, *flg = *(uint8_t**)(vp + 4); int sz = *(int*)(vp + 8);
    if(!obj || !flg || sz <= 0) return nullptr; if(sz > 110) sz = 110;
    uint8_t* best = nullptr; float bestD2 = STEAL_RADIUS * STEAL_RADIUS;
    for(int i = 0; i < sz; ++i) {
        if(flg[i] & 0x80) continue;
        uint8_t* v = obj + (size_t)i * 0xA2C;
        if(v == pVeh || *(uint32_t*)v != g_vtAuto) continue;
        void* drv = Drv(v);
        if(drv && (drv == g_lastPlayer || InGroup(drv))) continue;
        if(IsReservedVeh(GetVehRef(v), now)) continue;
        float q[3]; GetPos(v, q);
        float dx = q[0]-refPos[0], dy = q[1]-refPos[1], dz = q[2]-refPos[2], d2 = dx*dx+dy*dy+dz*dz;
        if(d2 < bestD2) { bestD2 = d2; best = v; }
    }
    return best;
}

DECL_HOOK(void*, LeaveCar_CreateFirstSubTask, void* self, void* ped)
{
    if(!g_allowLeave && g_lastPlayer && ped && ped != g_lastPlayer && IsAlive(ped) && InGroup(ped)) {
        uint8_t* pVeh = Veh(g_lastPlayer);
        uint8_t* fVeh = Veh(ped);
        if(pVeh && fVeh && fVeh != pVeh) return nullptr;
    }
    return LeaveCar_CreateFirstSubTask(self, ped);
}

DECL_HOOKv(PlayerPed_ProcessControl, void* self)
{
    PlayerPed_ProcessControl(self);
    uint32_t now = *g_timeMs;
    if(self != g_lastPlayer || now < g_lastScan) { g_lastPlayer = self; g_lastScan = now; ResetAll(); return; }
    if(now - g_lastScan < SCAN_MS) return;
    g_lastScan = now;

    uint8_t* pVeh = Veh(self);
    uint8_t* pp = g_pedPool ? *g_pedPool : nullptr; if(!pp) return;
    uint8_t* obj = *(uint8_t**)pp, *flg = *(uint8_t**)(pp + 4); int sz = *(int*)(pp + 8);
    if(!obj || !flg || sz <= 0) return; if(sz > 140) sz = 140;

    uint8_t* fol[MAX_MEMBERS]; int nf = 0;
    for(int i = 0; i < sz && nf < MAX_MEMBERS; ++i) {
        if(flg[i] & 0x80) continue;
        uint8_t* p = obj + (size_t)i * 0x7CC;
        if(p == self || !IsAlive(p) || !InGroup(p)) continue;
        fol[nf++] = p;
    }
    if(nf == 0) { g_inCarSince = 0; g_allowLeave = true; return; }

    if(!pVeh) {
        g_inCarSince = 0; g_allowLeave = true;
        for(int i = 0; i < nf; ++i) {
            uint8_t* fv = Veh(fol[i]); if(!fv) continue;
            Track* tr = FindTrack(GetPedRef(fol[i]));
            if(now - tr->leaveMs < ORDER_CD_MS) continue;
            void* t = TaskNew(0x80);
            if(t && (LeaveCarC(t, fv, 0, 0, true, false), GivePrimary(fol[i], t))) tr->leaveMs = now;
        }
        return;
    }

    g_allowLeave = false;
    if(!g_inCarSince) g_inCarSince = now;

    float pPos[3]; GetPos(pVeh, pPos);
    uint8_t* pMat = *(uint8_t**)(pVeh + 0x14);
    const float* pFwd = pMat ? (const float*)(pMat + 0x10) : nullptr;
    CVector dst = { pPos[0] - (pFwd ? pFwd[0]*10.0f : 0.0f), pPos[1] - (pFwd ? pFwd[1]*10.0f : 0.0f), pPos[2] };

    uint8_t* stolenCars[MAX_MEMBERS]; int nStolen = 0;
    for(int i = 0; i < nf; ++i) {
        uint8_t* fv = Veh(fol[i]);
        if(!fv || fv == pVeh || Drv(fv) != fol[i]) continue;
        stolenCars[nStolen++] = fv;
        Track* tr = FindTrack(GetPedRef(fol[i]));

        float fPos[3]; GetPos(fv, fPos);
        float dx = dst.x - fPos[0], dy = dst.y - fPos[1];
        float dist2 = dx*dx + dy*dy;
        float mdx = dst.x - tr->lastDst.x, mdy = dst.y - tr->lastDst.y;
        bool moved = (mdx*mdx + mdy*mdy) > (UPDATE_DIST * UPDATE_DIST);

        if(dist2 > STOP_DIST*STOP_DIST && (moved || now - tr->followMs >= 2000)) {
            void* t = TaskNew(0x90);
            if(t && (DrivePtC(t, fv, &dst, FOLLOW_SPEED, 0, 0, 12.0f, DRIVE_STYLE), GivePrimary(fol[i], t))) {
                tr->followMs = now; tr->lastDst = dst;
            }
        }
    }

    if(now - g_inCarSince < WAIT_FULL_MS) return;

    for(int i = 0; i < nf; ++i) {
        if(Veh(fol[i])) continue;
        Track* tr = FindTrack(GetPedRef(fol[i]));
        if(now - tr->stealMs < ORDER_CD_MS) continue;

        bool boarded = false;
        for(int c = 0; c < nStolen && !boarded; ++c) {
            for(int s = 0; s < 3; ++s) {
                if(!Pas(stolenCars[c], s)) {
                    void* t = TaskNew(0x80);
                    if(t && (EnterPasC(t, stolenCars[c], s, false), GiveGroup(fol[i], t))) {
                        tr->stealMs = now; tr->targetVehRef = GetVehRef(stolenCars[c]);
                        boarded = true; break;
                    }
                }
            }
        }
        if(boarded) continue;

        float fPos[3]; GetPos(fol[i], fPos);
        uint8_t* car = FindNearestCarToSteal(fPos, pVeh, now);
        if(!car) continue;
        void* t = TaskNew(0x80);
        if(t && (EnterDrvC(t, car), GiveGroup(fol[i], t))) {
            tr->stealMs = now; tr->targetVehRef = GetVehRef(car);
        }
    }
}

#define SYM(v, t, n) if(!(v = (t)aml->GetSym(h, n))) return
extern "C" void OnModLoad()
{
    void* h = aml->GetLibHandle("libGTASA.so"); if(!h) return;
    SYM(IsAlive, Bool1_t, "_ZNK4CPed7IsAliveEv");
    SYM(InGroup, Bool1_t, "_ZN10CPedGroups16IsInPlayersGroupEPK4CPed");
    SYM(GetPedRef, GetRef_t, "_ZN6CPools9GetPedRefEP4CPed");
    SYM(GetVehRef, GetRef_t, "_ZN6CPools13GetVehicleRefEP8CVehicle");
    SYM(g_timeMs, uint32_t*, "_ZN6CTimer22m_snTimeInMillisecondsE");
    SYM(g_pedPool, uint8_t**, "_ZN6CPools11ms_pPedPoolE");
    SYM(g_vehPool, uint8_t**, "_ZN6CPools15ms_pVehiclePoolE");
    uint32_t vt = (uint32_t)aml->GetSym(h, "_ZTV11CAutomobile");
    if(!vt) return; g_vtAuto = vt + 8;
    SYM(TaskNew, TaskNew_t, "_ZN5CTasknwEj");
    SYM(EnterDrvC, EnterDrv_t, "_ZN28CTaskComplexEnterCarAsDriverC1EP8CVehicle");
    SYM(EnterPasC, EnterPas_t, "_ZN31CTaskComplexEnterCarAsPassengerC1EP8CVehicleib");
    SYM(LeaveCarC, LeaveCar_t, "_ZN20CTaskComplexLeaveCarC1EP8CVehicleiibb");
    SYM(DrivePtC, DrivePt_t, "_ZN24CTaskComplexDriveToPointC1EP8CVehicleRK7CVectorfiifi");
    SYM(AddTask, AddTask_t, "_ZN16CPedIntelligence26AddTaskPrimaryMaybeInGroupEP5CTaskb");
    SYM(SetTask, SetTask_t, "_ZN12CTaskManager7SetTaskEP5CTaskib");
    HOOKSYM(LeaveCar_CreateFirstSubTask, h, "_ZN20CTaskComplexLeaveCar18CreateFirstSubTaskEP4CPed");
    HOOKSYM(PlayerPed_ProcessControl, h, "_ZN10CPlayerPed14ProcessControlEv");
}
