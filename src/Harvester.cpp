#include "Harvester.h"
#include "Engine.h"

namespace
{
constexpr int Harvest = 10;
constexpr int Guard = 5;
constexpr int Return = 12;
constexpr int Selling = 19;
constexpr int Construction = 18;
constexpr int MoveAction = 1;
constexpr int EnterAction = 3;
constexpr int HarvestAction = 6;
constexpr int MaxOrdersPerFrame = 4;
constexpr int PendingFrames = 90;
constexpr int ManualGraceFrames = 45;
constexpr int RetryFrames = 15;
constexpr int DockDiversionRadius = 6;
constexpr int OreRadius = 8;
constexpr int RecoveryRadius = 3 * OreRadius;
constexpr int MapSpan = 512;
constexpr int NoOreDistance = MapSpan * MapSpan * 2;
constexpr int OreSearchBudget = 2048;
constexpr unsigned UnitVtable = 0x7F5C70u;
constexpr unsigned BuildingVtable = 0x7E3EBCu;

struct WorldCoord { int x, y, z; };
enum MinerKind { Generic, Allied, Soviet, Epsilon, Foehn };
struct Candidate { CellStruct pos; int score; };
struct OreSearch
{
    CellStruct origin, goal;
    int ring, distance;
    bool pending;
    bool recovery = false;
    int cursor = 0;
    bool review = false;
    bool depleted = false;
    Candidate choices[4] = {};
    int options = 0;
    int nearestFree = NoOreDistance;
    Candidate closest = {};
};
struct Miner
{
    void* unit;
    int id;
    int seen;
    WorldCoord position;
    double load;
    int mission, status;
    void* destination;
    int progressFrame, nextCheck, manualUntil;
    int attempts;
    bool fullPending, fromHarvest, protectedOrder;
    int pendingDockId, pendingUntil;
    CellStruct clearingGoal, clearingExit, clearingOrigin;
    int clearingUntil;
    OreSearch nearest;
    int fullRetryFrame = 0;
    void* oreClaim = nullptr;
    int oreUntil = 0;
    void* yieldCell = nullptr;
    int yieldUntil = 0;
    CellStruct jam = {};
    int jamCount = 0, avoidUntil = 0;
    int storage = 0;
    CellStruct assigned = {};
    bool managed = false;
    int reviewAt = 0;
    int jamFrame = -1, jamSeverity = 0;
    CellStruct jamHistory = {};
    int kind = Generic, harvestTicks = 8, lastGain = 0, lastAdvance = 0;
    int waitUntil = 0, parkedUntil = 0;
    void* parking = nullptr;
    int misses = 0;
    unsigned sleepRevision = 0;
#ifndef SA_HARVESTER_NO_LOG
    struct Metrics {
        int start, empty, wait, fillStart, fill, fills, lastTrip, cycle, cycles, amount, trips;
        int recovering, recovered, stalls, changes, workers, samples, report;
        DWORD clock;
    } stats = {};
#endif
};
struct Dock
{
    void* building;
    void* type;
    int id;
    WorldCoord position;
    void* cell;
    void* queueCell;
    void* occupant;
    void* waiting;
    void* claimant;
    bool unavailable, multipleClaims;
    void* linked = nullptr;
    void* recoveryLeader = nullptr;
};

Miner miners[256];
Dock docks[128];
int minerCount, dockCount;
int lastFrame = -1;
unsigned mapGeneration = 1;
int fieldBudget = 0, routeBudget = 2;
int nodeBudget = 1024, probeBudget=8192;
bool routesDeferred = false;
unsigned topologyRevision = 1;
constexpr int DefaultFieldLimit = 14;
int fieldLimit = DefaultFieldLimit;
int firstMiner = 0;
int nextYieldFrame = 0;
void* lastScenario;
void* lastOwner;
bool fullEnabled, clearEnabled, nearestEnabled, multiplayerEnabled, initialized;
#ifdef SA_HARVESTER_NO_LOG
constexpr bool detailLog = false;
#else
bool detailLog;
#endif
int stallFrames;
#ifndef SA_HARVESTER_NO_LOG
struct Perf { int scans, probes, fields, hits, nodes, routes, cached, deferred, skipped; };
Perf perf;
#define COUNT_PERF(name) do { if(detailLog) ++perf.name; } while(false)
#else
#define COUNT_PERF(name) ((void)0)
#endif

template<class T> T read(const void* object, unsigned offset)
{
    return *reinterpret_cast<const T*>(static_cast<const char*>(object) + offset);
}

template<class Fn> Fn method(const void* object, unsigned slot)
{
    return read<Fn>(read<void*>(object, 0), slot);
}

template<class T, unsigned N> constexpr int countOf(const T (&)[N]) { return N; }

void reset()
{
    ++mapGeneration;
#ifndef SA_HARVESTER_NO_LOG
    perf={};
#endif
    firstMiner = 0;
    minerCount = 0;
    dockCount = 0;
    lastFrame = -1;
    nextYieldFrame = 0;
    lastScenario = lastOwner = nullptr;
}

void loadSettings()
{
    const wchar_t* section = L"HarvesterAssist";
    const wchar_t* iniPath = EngineIniPath();
    fullEnabled = (iniPath ? GetPrivateProfileIntW(section, L"AutoFull", 0, iniPath) : 0) != 0;
    clearEnabled = (iniPath ? GetPrivateProfileIntW(section, L"AutoClear", 0, iniPath) : 0) != 0;
    nearestEnabled = iniPath && GetPrivateProfileIntW(section, L"AutoNearestOre", 1, iniPath) != 0;
    multiplayerEnabled =
        iniPath && GetPrivateProfileIntW(section, L"EnableMultiplayer", 0, iniPath) != 0;
#ifndef SA_HARVESTER_NO_LOG
    detailLog = iniPath && GetPrivateProfileIntW(section, L"Log", 0, iniPath) != 0;
#endif
    stallFrames = (iniPath ? GetPrivateProfileIntW(section, L"StallFrames", 150, iniPath) : 150);
    if (stallFrames < 60 || stallFrames > 900) stallFrames = 150;
    fieldLimit = iniPath ? GetPrivateProfileIntW(section, L"MaxMinersPerField", DefaultFieldLimit, iniPath)
                         : DefaultFieldLimit;
    if (fieldLimit < 1 || fieldLimit > 64) fieldLimit = DefaultFieldLimit;
    initialized = true;
}

bool isType(const void* type, const char* id)
{
    return lstrcmpiA(static_cast<const char*>(type) + OFF_TYPE_ID, id) == 0;
}

bool isRefinery(const void* type)
{
    return isType(type, "GAREFN") || isType(type, "NAREFN") ||
           isType(type, "CAREFN") || isType(type, "YARIREFN") ||
           isType(type, "FAREFN") || isType(type, "YAMREF") || isType(type, "GAOREP");
}

int cellX(const WorldCoord& pos) { return pos.x / 256; }
int cellY(const WorldCoord& pos) { return pos.y / 256; }

int cellDistance(const WorldCoord& from, const WorldCoord& to)
{
    const int dx = cellX(from) - cellX(to);
    const int dy = cellY(from) - cellY(to);
    return dx * dx + dy * dy;
}

bool sameZone(void* unit, const WorldCoord& pos)
{
    using Fn = bool (__attribute__((thiscall)) *)(void*, const WorldCoord*);
    return method<Fn>(unit, OFF_VT_SAME_ZONE)(unit, &pos);
}

#include "Scan.inc"
bool collectDocks(void* owner)
{
    using DockCoords = WorldCoord* (__attribute__((thiscall)) *)(void*, WorldCoord*, void*);
    using CellUnit = void* (__attribute__((thiscall)) *)(void*, bool);
    void** buildings = nullptr;
    const int count = VectorItems(ADDR_BLD_ARR, &buildings);
    dockCount = 0;
    const int visits=buildingScan.begin(buildings,count,15);
    for (int k=0;k<visits;++k)
    {
        const int i=buildingScan.slot(k);
        void* building = buildings[i];
        if (!Alive(building) || read<unsigned>(building, 0) != BuildingVtable ||
            read<void*>(building, OFF_OWNER) != owner) continue;
        const int mission = read<int>(building, OFF_MISSION_CURRENT);
        if (mission == Selling || mission == Construction) continue;
        void* type = read<void*>(building, OFF_BLD_TYPE);
        if (!PlausiblePointer(type) || !isRefinery(type)) continue;
        if (dockCount == countOf(docks)) { buildingScan.due=lastFrame; return false; }

        buildingScan.keep(i,building);
        WorldCoord position = {};
        method<DockCoords>(building, OFF_VT_DOCK_COORDS)(building, &position, nullptr);
        void* cell = MapCell(cellX(position), cellY(position));
        const int id = ObjectId(building);
        if (!cell || id < 0) continue;
        const auto unitAt = reinterpret_cast<CellUnit>(FN_CELL_GET_UNIT);
        void* occupant = unitAt(cell, false);
        const int queueX = read<int>(type, OFF_BLD_TYPE_QUEUE_CELL);
        const int queueY = read<int>(type, OFF_BLD_TYPE_QUEUE_CELL + 4);
        const auto origin = read<WorldCoord>(building, OFF_OBJ_LOCATION);
        void* queueCell = (queueX || queueY) && queueX >= -16 && queueX <= 16 &&
            queueY >= -16 && queueY <= 16
            ? MapCell(cellX(origin) + queueX, cellY(origin) + queueY) : nullptr;
        void* waiting = queueCell && queueCell != cell ? unitAt(queueCell, false) : nullptr;
        const int size = read<int>(building, OFF_RADIO_LINKS_SIZE);
        auto items = read<void**>(building, OFF_RADIO_LINKS_ITEMS);
        const bool unknownLinks = size != 1 || !PlausiblePointer(items);
        docks[dockCount++] = {building, type, id, position, cell, queueCell, occupant, waiting,
                              unknownLinks ? nullptr : *items, unknownLinks, false};
        docks[dockCount - 1].linked = docks[dockCount - 1].claimant;
    }
    return true;
}

bool mineStage(const Miner& miner)
{
    // Mission_Harvest states 0/1 find and collect ore. States 2/3 head to the refinery.
    return miner.mission == Harvest && (miner.status == 0 || miner.status == 1);
}

bool refineryMission(int mission)
{
    return mission == MISSION_ENTER || mission == MISSION_UNLOAD || mission == Return;
}

bool returnStage(const Miner& miner)
{
    return refineryMission(miner.mission) ||
           (miner.mission == Harvest && (miner.status == 2 || miner.status == 3));
}

bool selected(void* object, void** selection, int count)
{
    for (int i = 0; i < count; ++i)
        if (selection[i] == object) return true;
    return false;
}

bool progresses(const Miner& miner, const WorldCoord& pos, double load)
{
    return miner.position.x != pos.x || miner.position.y != pos.y ||
           miner.load != load;
}

bool hasOreAt(void* cell);

#include "Economy.inc"

Miner* observe(void* unit, int frame, bool userSelected)
{
    using StoragePercent = double (__attribute__((thiscall)) *)(void*);
    const int id = ObjectId(unit);
    if (id < 0) return nullptr;
    const double load = method<StoragePercent>(unit, OFF_VT_STORAGE_PERCENT)(unit);
    if (!(load >= 0.0 && load <= 1.0)) return nullptr;
    const auto pos = read<WorldCoord>(unit, OFF_OBJ_LOCATION);
    const int mission = read<int>(unit, OFF_MISSION_CURRENT);
    const int status = read<int>(unit, OFF_MISSION_STATUS);
    void* destination = read<void*>(unit, OFF_FOOT_DESTINATION);
    const int queued = read<int>(unit, OFF_MISSION_QUEUED);
    const bool manual = userSelected || queued != -1;

    int index = 0;
    while (index < minerCount && (miners[index].unit != unit || miners[index].id != id))
        ++index;
    if (index == minerCount)
    {
        if (minerCount == countOf(miners)) return nullptr;
        ++minerCount;
        miners[index] = {unit, id, frame, pos, load, mission, status, destination,
                         frame, 0, manual ? frame + ManualGraceFrames : 0,
                         0, false, mission == Harvest, manual, -1, 0, {}, {}, {}, 0, {}};
        return &miners[index];
    }

    Miner& miner = miners[index];
#ifndef SA_HARVESTER_NO_LOG
    recordEconomy(miner,frame,load,pos);
#endif
    if (load > miner.load)
    {
        const int delta=frame-miner.lastGain;
        if (miner.lastGain && delta>0 && delta<=90)
            miner.harvestTicks=(3*miner.harvestTicks+delta+2)/4;
        miner.lastGain=frame;
    }
    if (load < miner.load) miner.lastGain=0;
    if (cellDistance(pos,miner.position) || load!=miner.load) miner.lastAdvance=frame;
    if (manual) miner.manualUntil = frame + ManualGraceFrames;
    const bool protectedOrder = frame < miner.manualUntil;
    if (progresses(miner, pos, load) || protectedOrder)
        miner.progressFrame = frame;
    if (load != miner.load || manual) miner.attempts = 0;
    if (load < 1.0 || protectedOrder) miner.fullPending = false;
    if (load == 1.0 && miner.load < 1.0 && !protectedOrder)
    {
        miner.fullPending = true;
        miner.fullRetryFrame = frame;
    }
    const bool otherOrder = queued != -1 && queued != Harvest && !refineryMission(queued) &&
        !(queued == MISSION_MOVE && (miner.clearingUntil || miner.yieldCell || miner.parking));
    if (userSelected || otherOrder || load!=miner.load || refineryMission(mission) ||
        (mission==MISSION_MOVE && destination && destination!=miner.parking))
    {
        miner.waitUntil=0;
        miner.parking=nullptr;
    }
    if (userSelected || otherOrder || load != miner.load || refineryMission(mission) ||
        (miner.managed && frame >= miner.oreUntil && destination != MapCell(miner.assigned.X, miner.assigned.Y)))
        miner.managed = false;
    if (miner.managed && mission == Harvest && status == 1) miner.managed = false;
    if (miner.nearest.review && (!miner.managed || mission != Harvest || status != 0))
        miner.nearest.pending = false;
    if (miner.nearest.recovery && (pos.x != miner.position.x || pos.y != miner.position.y ||
        (mission != Harvest && mission != Guard))) miner.nearest.pending = false;
    if (userSelected || otherOrder || load != miner.load || refineryMission(mission))
    {
        miner.jamCount = miner.avoidUntil = 0;
        if (miner.nearest.recovery) miner.nearest.pending = false;
    }
    if (userSelected || otherOrder || load != miner.load || frame >= miner.oreUntil ||
        refineryMission(mission)) miner.oreClaim = nullptr;
    if (userSelected || otherOrder || load != miner.load || frame >= miner.yieldUntil ||
        (mission == MISSION_MOVE && destination && destination != miner.yieldCell) ||
        refineryMission(mission)) miner.yieldCell = nullptr;
    if (userSelected || otherOrder || (load > 0.0 && load != miner.load) ||
        (refineryMission(mission) && load > 0.0)) miner.nearest.pending = false;
    else if (nearestEnabled && miner.load > 0.0 && load == 0.0 &&
             (returnStage(miner) || refineryMission(mission)))
        miner.nearest = {{}, {}, -1, NoOreDistance, true};
    // Only on a genuine transition away from a mined-out tile, not every harvest tick.
    if (miner.nearest.depleted && (mission != Harvest || status == 1 || protectedOrder))
        miner.nearest.pending = false;
    if (nearestEnabled && !protectedOrder && mission == Harvest && (status == 0 || status == 4) &&
        miner.mission == Harvest && miner.status == 1 && load > 0.0 && load < 1.0 &&
        !hasOreAt(MapCell(cellX(miner.position), cellY(miner.position))))
        miner.nearest = {{}, {}, -1, NoOreDistance, true, false, 0, false, true};
    if (frame >= miner.pendingUntil || load < miner.load) miner.pendingDockId = -1;
    if (userSelected || load > 0.0 || frame >= miner.clearingUntil)
        miner.clearingUntil = 0;
    if (mission == Harvest) miner.fromHarvest = true;
    else if (!miner.parking && !miner.yieldCell && mission != Guard && mission != MISSION_ENTER &&
             mission != MISSION_UNLOAD && mission != Return) miner.fromHarvest = false;

    miner.seen = frame;
    miner.position = pos;
    miner.load = load;
    miner.mission = mission;
    miner.status = status;
    miner.destination = destination;
    miner.protectedOrder = protectedOrder;
    if (!mineStage(miner)) miner.fullPending = false;
    return &miner;
}

bool compatible(const Miner& miner, const Dock& dock)
{
    void* type = read<void*>(miner.unit, OFF_UNIT_TYPE);
    auto types = read<void**>(type, OFF_TYPE_DOCK_ITEMS);
    const int count = read<int>(type, OFF_TYPE_DOCK_COUNT);
    if (count < 1 || count > 32 || !PlausiblePointer(types)) return false;
    for (int i = 0; i < count; ++i)
        if (types[i] == dock.type) return true;
    return false;
}

bool canEnter(void* unit, const Dock& dock)
{
    using MouseOverObject = int (__attribute__((thiscall)) *)(void*, void*, bool);
    return method<MouseOverObject>(unit, OFF_VT_MOUSEOVER_OBJECT)(unit, dock.building, true)
        == EnterAction;
}

void claim(Dock& dock, void* unit)
{
    if (!dock.claimant) dock.claimant = unit;
    else if (dock.claimant != unit) dock.multipleClaims = true;
}

bool closerDock(const Dock& dock, int distance, const Dock* best, int bestDistance)
{
    return !best || distance < bestDistance ||
        (distance == bestDistance && dock.id < best->id);
}

int routeCost(const Miner&, CellStruct, CellStruct);
CellStruct gridOf(const WorldCoord&);
Dock* selectReturnDock(const Miner& miner, bool recovery)
{
    const Dock* nearest = nullptr;
    int nearestDistance = 0;
    // Locate the reference dock even when it is occupied or reserved.
    for (int i = 0; i < dockCount; ++i)
    {
        const Dock& dock = docks[i];
        const int distance = cellDistance(miner.position, dock.position);
        if (dock.unavailable || !closerDock(dock, distance, nearest, nearestDistance) ||
            !compatible(miner, dock) || !sameZone(miner.unit, dock.position)) continue;
        nearest = &dock;
        nearestDistance = distance;
    }
    if (!nearest) return nullptr;

    Dock* free = nullptr;
    Dock* own = nullptr;
    int freeDistance = 0;
    int ownDistance = 0;
    for (int i = 0; i < dockCount; ++i)
    {
        Dock& dock = docks[i];
        const bool leader = recovery && dock.recoveryLeader == miner.unit;
        const bool ownClaim = leader || (recovery && dock.claimant == miner.unit);
        if (dock.unavailable || dock.occupant || (dock.multipleClaims && !leader) ||
            (dock.waiting && (!recovery || dock.waiting != miner.unit)) ||
            (dock.claimant && !ownClaim) ||
            cellDistance(nearest->position, dock.position) >
                DockDiversionRadius * DockDiversionRadius) continue;

        Dock*& best = ownClaim ? own : free;
        int& bestDistance = ownClaim ? ownDistance : freeDistance;
        if ((&dock != nearest && (!compatible(miner, dock) || !sameZone(miner.unit, dock.position))) ||
            !canEnter(miner.unit, dock)) continue;
        const int distance = miner.kind==Allied ? cellDistance(miner.position,dock.position) :
            routeCost(miner,gridOf(miner.position),gridOf(dock.position));
        if (distance>=NoOreDistance || !closerDock(dock,distance,best,bestDistance)) continue;
        best = &dock;
        bestDistance = distance;
    }
    return free ? free : own;
}

bool cellAction(void* unit, int x, int y, int expected)
{
    using MouseOverCell = int (__attribute__((thiscall)) *)(void*, const CellStruct*, bool, bool);
    WorldCoord pos = {x * 256 + 128, y * 256 + 128, 0};
    if (!CellFloor(x, y, &pos.z) || !sameZone(unit, pos)) return false;
    const CellStruct grid = {static_cast<short>(x), static_cast<short>(y)};
    return method<MouseOverCell>(unit, OFF_VT_MOUSEOVER_CELL)(unit, &grid, true, true)
        == expected;
}

void* assignedCell(const Miner&);
#include "Fleet.inc"
bool oreAvailable(void* unit, void* cell, int x, int y)
{
    const Miner* first = nullptr;
    int best = 0;
    const WorldCoord goal = {x * 256, y * 256, 0};
    for (int i=fleetIndex.first(cell); i>=0; i=fleetIndex.next[i])
    {
        const Miner& m = miners[i];
        if (m.oreClaim == cell) return m.unit == unit;
        if (m.yieldCell || m.oreClaim || !mineStage(m) || m.load >= 1.0 ||
            m.destination != cell) continue;
        if (m.protectedOrder && m.unit != unit) return false;
        const int distance = cellDistance(m.position, goal);
        if (!first || distance < best || (distance == best && m.id < first->id))
        {
            first = &m;
            best = distance;
        }
    }
    return !first || first->unit == unit;
}

bool hasOreAt(void* cell)
{
    using OreValue = int (__attribute__((thiscall)) *)(void*);
    using IsShrouded = bool (__attribute__((thiscall)) *)(void*);
    if (!cell || (IsNetworkMatch(GameMode()) &&
        reinterpret_cast<IsShrouded>(FN_CELL_IS_SHROUDED)(cell))) return false;
    return reinterpret_cast<OreValue>(FN_CELL_ORE_VALUE)(cell) > 0;
}

bool canHarvest(void* unit, int x, int y)
{
    void* cell = MapCell(x, y);
    if (!hasOreAt(cell)) return false;
    using CellUnit = void* (__attribute__((thiscall)) *)(void*, bool);
    void* occupant = reinterpret_cast<CellUnit>(FN_CELL_GET_UNIT)(cell, false);
    return (!occupant || occupant == unit) && oreAvailable(unit, cell, x, y) &&
        cellAction(unit, x, y, HarvestAction);
}

bool findOreNear(void* unit, int x, int y, const CellStruct* excluded, CellStruct& goal)
{
    int bestDistance = OreRadius * OreRadius + 1;
    for (int dy = -OreRadius; dy <= OreRadius; ++dy)
    {
        for (int dx = -OreRadius; dx <= OreRadius; ++dx)
        {
            if (excluded && x + dx == excluded->X && y + dy == excluded->Y) continue;
            const int distance = dx * dx + dy * dy;
            if (distance >= bestDistance || !canHarvest(unit, x + dx, y + dy)) continue;
            bestDistance = distance;
            goal = {static_cast<short>(x + dx), static_cast<short>(y + dy)};
        }
    }
    return bestDistance <= OreRadius * OreRadius;
}

bool order(const Miner& miner, int mission, void* destination)
{
    return destination && ObjectId(miner.unit) == miner.id &&
        SendOrder(miner.unit, mission, destination);
}

bool dispatchFull(Miner& miner, int frame, bool recovery)
{
    Dock* dock = selectReturnDock(miner, recovery);
    if (!dock || routesDeferred) return false;
    if (!order(miner, MISSION_ENTER, dock->building)) return false;
    claim(*dock, miner.unit);
    miner.fullPending = false;
    fleetIndex.dirty=true;
    miner.pendingDockId = dock->id;
    miner.pendingUntil = frame + PendingFrames;
    if (detailLog) LogEvent(recovery ? "harvester: recover unload" : "harvester: full unload");
    return true;
}

bool orderOnCell(Miner& miner, int mission, const CellStruct& cell)
{
    void* target = MapCell(cell.X, cell.Y);
    if (!order(miner, mission, target)) return false;
    fleetIndex.dirty=true;
    if (mission==Harvest) miner.misses=0;
    miner.oreClaim = mission == Harvest ? target : nullptr;
    miner.oreUntil = lastFrame + PendingFrames;
    miner.managed = mission == Harvest;
    miner.assigned = cell;
    miner.reviewAt = lastFrame + 30;
    return true;
}

bool isDockCell(void* cell)
{
    for (int i = 0; i < dockCount; ++i)
        if (docks[i].cell == cell || docks[i].queueCell == cell) return true;
    return false;
}

bool findExit(const Miner& miner, const CellStruct& ore, CellStruct& exit)
{
    using CellUnit = void* (__attribute__((thiscall)) *)(void*, bool);
    using CellBuilding = void* (__attribute__((thiscall)) *)(void*);
    const auto unitAt = reinterpret_cast<CellUnit>(FN_CELL_GET_UNIT);
    const auto buildingAt = reinterpret_cast<CellBuilding>(FN_CELL_GET_BUILDING);
    constexpr int directions[][2] = {{1, 0}, {0, 1}, {-1, 0}, {0, -1},
                                     {1, 1}, {-1, 1}, {-1, -1}, {1, -1}};
    int bestDistance = 512 * 512 * 2;
    bool found = false;
    for (const auto& direction : directions)
    {
        const int x = cellX(miner.position) + direction[0];
        const int y = cellY(miner.position) + direction[1];
        const int dx = x - ore.X, dy = y - ore.Y;
        const int distance = dx * dx + dy * dy;
        if (distance >= bestDistance) continue;
        void* cell = MapCell(x, y);
        if (!cell || isDockCell(cell) || unitAt(cell, false) || buildingAt(cell) ||
            !cellAction(miner.unit, x, y, MoveAction)) continue;
        exit = {static_cast<short>(x), static_cast<short>(y)};
        bestDistance = distance;
        found = true;
    }
    return found;
}

bool yieldAtOre(Miner& miner, int frame, CellStruct current)
{
    if (frame < nextYieldFrame || hasOreAt(MapCell(current.X, current.Y))) return false;
    if (!positions.crowded(miner,8,true)) return false;
    for (int dy = -1; dy <= 1; ++dy)
    for (int dx = -1; dx <= 1; ++dx)
    {
        if ((!dx && !dy) || !hasOreAt(MapCell(current.X + dx, current.Y + dy))) continue;
        const CellStruct away = {static_cast<short>(current.X - dx),
                                 static_cast<short>(current.Y - dy)};
        CellStruct exit = {};
        if (!findExit(miner, away, exit) ||
            (exit.X - current.X) * dx + (exit.Y - current.Y) * dy >= 0 ||
            !orderOnCell(miner, MISSION_MOVE, exit)) continue;
        miner.yieldCell = MapCell(exit.X, exit.Y);
        miner.yieldUntil = frame + stallFrames;
        miner.nearest.pending = false;
        nextYieldFrame = frame + RetryFrames;
        return true;
    }
    return false;
}

bool recoverField(Miner& miner, int frame)
{
    const CellStruct here = {static_cast<short>(cellX(miner.position)),
                             static_cast<short>(cellY(miner.position))};
    const int dx = here.X - miner.jam.X, dy = here.Y - miner.jam.Y;
    if (!miner.jamCount || dx * dx + dy * dy > 25)
    {
        miner.jam = here;
        miner.jamCount = 0;
    }
    if (miner.jamCount < 4) ++miner.jamCount;
#ifndef SA_HARVESTER_NO_LOG
    if (detailLog && !miner.stats.recovering)
    {
        ++miner.stats.stalls;
        miner.stats.recovering=frame;
    }
#endif
    miner.jamFrame = frame;
    miner.jamHistory = miner.jam;
    miner.jamSeverity = miner.jamCount;
    miner.avoidUntil = frame + (miner.jamCount == 1 ? 300 : miner.jamCount == 2 ? 600 : 1200);
    if (miner.jamCount >= 3 && yieldAtOre(miner, frame, here)) return true;
    miner.nearest = {{}, {}, -1, NoOreDistance, true, true};
    return false;
}

bool clearDock(Miner& miner, int frame)
{
    CellStruct cell = {};
    const CellStruct current = {static_cast<short>(cellX(miner.position)),
                                static_cast<short>(cellY(miner.position))};
    const bool found = findOreNear(miner.unit, current.X, current.Y, &current, cell);
    // Restarting an already-current Harvest mission can leave its old state in place.
    // An empty blocker leaves on a Move order, then resumes harvesting once out of the way.
    CellStruct exit = {};
    if (!findExit(miner, found ? cell : current, exit) ||
        !orderOnCell(miner, MISSION_MOVE, exit)) return false;
    miner.clearingGoal = found ? cell : current;
    miner.clearingExit = exit;
    miner.clearingOrigin = current;
    miner.clearingUntil = frame + stallFrames;
    if (!found && nearestEnabled) miner.nearest = {{}, {}, -1, NoOreDistance, true};
    if (detailLog) LogEvent("harvester: clear dock move");
    return true;
}

bool occupiesDock(const Miner& miner, bool includeQueue)
{
    for (int i = 0; i < dockCount; ++i)
        if (docks[i].occupant == miner.unit ||
            (includeQueue && docks[i].waiting == miner.unit)) return true;
    return false;
}

bool readyForNearest(const Miner& miner)
{
    if (miner.pendingDockId >= 0 || returnStage(miner) ||
        (miner.mission != Harvest && miner.mission != Guard) || occupiesDock(miner, true))
        return false;
    for (int i = 0; i < dockCount; ++i)
        if (docks[i].claimant == miner.unit) return false;
    return true;
}


// Local supply is measured in harvest steps, not credits. Only cache map data;
// occupancy, cargo and pending orders must reflect earlier sends in this same frame.
#include "Blocks.inc"
int oreUnits(int x, int y)
{
    if (x < 0 || y < 0 || x >= MapSpan || y >= MapSpan) return 0;
    const int key = y * MapSpan + x;
    OreSample& slot = samples[key];
    if (slot.generation != mapGeneration || lastFrame - slot.frame >= 15)
    {
        void* cell = MapCell(x, y);
        const int units = hasOreAt(cell) ? 1 + read<unsigned char>(cell, 0x11Eu) : 0;
        if (slot.generation==mapGeneration && (!slot.units != !units))
            changedBlock(x,y);
        slot = {mapGeneration, lastFrame, units};
        rememberOre(x,y,units);
    }
    return slot.units;
}




void* assignedCell(const Miner& m)
{
    if (m.load >= 1.0 || m.yieldCell || m.pendingDockId >= 0 || returnStage(m)) return nullptr;
    if (m.oreClaim) return m.oreClaim;
    if (!mineStage(m)) return nullptr;
    return m.status == 1 ? MapCell(cellX(m.position), cellY(m.position)) : m.destination;
}

// Whole-field membership is separate from the five-cell supply window.
// Index both grid coordinates and cell pointers, without dereferencing order targets.
struct PatchNode { int key, group, next; void* cell; };
struct PatchIndex
{
    unsigned generation, revision;
    int expires, count, head, group, budget, groupStart, audit;
    int buckets[4096];
    PatchNode nodes[MapSpan * MapSpan + 1];
} patches;

int bucket(void* cell) { return (reinterpret_cast<ULONG_PTR>(cell) >> 4) & 4095; }

int patchOf(void* cell)
{
    if (cell)
        for (int i = patches.buckets[bucket(cell)]; i; i = patches.nodes[i].next)
            if (patches.nodes[i].cell == cell) return patches.nodes[i].group;
    return 0;
}

void addPatchCell(int x, int y, void* cell)
{
    int& first = patches.buckets[bucket(cell)];
    patches.nodes[++patches.count] = {y * MapSpan + x, patches.group, first, cell};
    first = patches.count;
}

bool patchPending() { return patches.head <= patches.count && patches.head > 0; }

void beginPatches()
{
    probeBudget=8192;
    patches.budget = 512;
    nodeBudget=1024;
    routesDeferred=false;
    // Audit a slice of the active index. Rebuild lazily on depletion/regrowth,
    // not on every expiry of the ore quantity cache.
    if (patches.generation==mapGeneration && !patchPending() && patches.count)
    {
        const int quota=patches.count<48 ? patches.count : 48;
        for (int i=0;i<quota;++i)
        {
            if (++patches.audit>patches.count) patches.audit=1;
            const int key=patches.nodes[patches.audit].key;
            if (!oreUnits(key%MapSpan,key/MapSpan)) { changedBlock(key%MapSpan,key/MapSpan); break; }
        }
    }
    if (patches.generation != mapGeneration || (!patchPending() &&
        (patches.revision!=topologyRevision || lastFrame>=patches.expires)))
    {
        patches.generation = mapGeneration;
        patches.count = patches.group = patches.head = 0;
        for (int& value : patches.buckets) value = 0;
        patches.revision=topologyRevision;
        patches.audit=0;
        patches.expires = lastFrame + 150;
    }
}

// Split thin, one-tile necks only between dense lobes; leave short lines intact.
bool narrowLink(int x,int y,int u,int v)
{
    const int dx=u-x, dy=v-y;
    if (dx && dy) return false;
    if (oreUnits(x+dy,y-dx) || oreUnits(x-dy,y+dx) ||
        oreUnits(u+dy,v-dx) || oreUnits(u-dy,v+dx)) return false;
    int left=0,right=0;
    for(int k=1;k<=5;++k)
    {
        const int a=x-k*dx,b=y-k*dy,c=u+k*dx,d=v+k*dy;
        if (!left && oreUnits(a,b) && oreUnits(a+dy,b-dx) && oreUnits(a-dy,b+dx)) left=k;
        if (!right && oreUnits(c,d) && oreUnits(c+dy,d-dx) && oreUnits(c-dy,d+dx)) right=k;
        if (left && right) return left==right || (left-right==(dx+dy));
    }
    return false;
}
void expandPatch()
{
    while (patchPending() && patches.budget > 0)
    {
        --patches.budget;
        const int key = patches.nodes[patches.head++].key;
        const int x = key % MapSpan, y = key / MapSpan;
        for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx)
        {
            if (!dx && !dy) continue;
            const int u = x+dx, v = y+dy;
            void* cell = MapCell(u,v);
            if (!cell || patchOf(cell) || !oreUnits(u,v)) continue;
            if (narrowLink(x,y,u,v)) continue;
            // Long continuous deposits are divided into bounded work areas.
            if (patches.count-patches.groupStart >= 1024) continue;
            addPatchCell(u,v,cell);
        }
    }
    if (!patchPending() && lastFrame >= patches.expires) patches.expires = lastFrame + 150;
}

// -1 means resume the unfinished flood next frame, never assume spare capacity.
int patchUse(const Miner& self, int x, int y)
{
    if (minerCount <= fieldLimit) return 0;
    void* cell = MapCell(x,y);
    if (!hasOreAt(cell)) return fieldLimit;
    int group = patchOf(cell);
    if (!group)
    {
        if (patchPending() || patches.budget <= 0) return -1;
        group = ++patches.group;
        patches.groupStart = patches.count;
        patches.head = patches.count + 1;
        addPatchCell(x,y,cell);
        expandPatch();
    }
    if (group == patches.group && patchPending()) return -1;
    fleetIndex.ensure();
    // New cells can join a group while it is being expanded.
    struct Usage { unsigned epoch; int nodes, group, count; };
    static Usage cache[512];
    auto& u=cache[group&511];
    if (u.epoch!=fleetIndex.epoch || u.nodes!=patches.count || u.group!=group)
    {
        u={fleetIndex.epoch,patches.count,group,0};
        for (int i=0;i<minerCount;++i)
            if (patchOf(fleetIndex.target[i])==group) ++u.count;
    }
    return u.count-(patchOf(assignedCell(self))==group);
}

int spaceLimit(int tiles, int percent)
{
    if (tiles <= 0) return 0;
    const int rate = tiles <= 5 ? 65 : tiles <= 10 ? 75 : tiles <= 20 ? 85 : 90;
    const int base = tiles <= 2 ? 1 : (tiles * rate + 99) / 100;
    const int adjusted = base * percent / 100;
    return adjusted > 0 ? adjusted : 1;
}

int demand(const Miner& m)
{
    const int need = static_cast<int>((1.0 - m.load) * m.storage + 0.5);
    return m.load >= 1.0 ? 0 : need > 0 ? need : 1;
}

struct Field { int tiles, supply, used, reserved, capacity, edgeCost; };
int reservedDemand(const Miner& m, int squared)
{
    if (m.protectedOrder || m.status==1 || squared<=9) return demand(m);
    int weight=squared<=100 ? 80 : 60;
    if (m.lastAdvance && lastFrame-m.lastAdvance>=stallFrames)
        weight=lastFrame-m.lastAdvance>=2*stallFrames ? 0 : weight/2;
    return (demand(m)*weight+50)/100;
}

bool inZone(void* unit, int x, int y)
{
    WorldCoord point = {x * 256 + 128, y * 256 + 128, 0};
    return CellFloor(x, y, &point.z) && sameZone(unit, point);
}

// Only share geography. Recompute all claimants, pressure and cargo on each visit.
struct LocalArea
{
    unsigned generation, revision;
    int key,kind,frame,count,supply;
    unsigned char offsets[81];
    void* cells[81];
    unsigned char lookup[128];
};
LocalArea areas[1024];
const LocalArea& localArea(const Miner& self,int x,int y)
{
    const int key=y*MapSpan+x;
    LocalArea& area=areas[(x+y*67+self.kind*149)&1023];
    if (area.generation==mapGeneration && area.key==key && area.kind==self.kind &&
        area.revision==areaRevision(x,y) && lastFrame-area.frame<15)
    { COUNT_PERF(hits); return area; }
    for(auto& entry:area.lookup) entry=0;
    area.generation=mapGeneration;
    area.kind=self.kind;
    area.key=key;
    area.frame=lastFrame;
    area.supply=0;
    bool seen[121] = {};
    auto& queue=area.offsets;
    auto& cells=area.cells;
    int count=1;
    queue[0]=60;
    seen[60]=true;
    for (int k = 0; k < count; ++k)
    {
        const int a = queue[k] % 11 - 5, b = queue[k] / 11 - 5;
        cells[k] = MapCell(x + a, y + b);
        int slot=fleetHash(cells[k])&127;
        while(area.lookup[slot]) slot=(slot+1)&127;
        area.lookup[slot]=k+1;
        area.supply += oreUnits(x + a, y + b);
        for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx)
        {
            if (!dx && !dy) continue;
            int u = a + dx, v = b + dy;
            if (u*u + v*v > 25) continue;
            if (seen[(v+5)*11+u+5]) continue;
            if (!oreUnits(x + u, y + v))
            {
                u += dx; v += dy;
                if (u*u + v*v > 25 || !oreUnits(x + u, y + v) ||
                    !cellAction(self.unit, x + a + dx, y + b + dy, MoveAction)) continue;
            }
            const int index = (v+5)*11 + u+5;
            if (seen[index]) continue;
            seen[index] = true;
            if (inZone(self.unit, x + u, y + v)) queue[count++] = index;
        }
    }
    area.count=count;
    area.revision=areaRevision(x,y);
    return area;
}

Field inspectField(const Miner& self, int x, int y)
{
    COUNT_PERF(fields);
    fleetIndex.ensure();
    const LocalArea& area=localArea(self,x,y);
    const auto& cells=area.cells;
    const auto& queue=area.offsets;
    const int count=area.count;
    Field f={};
    f.tiles=count;
    f.supply=area.supply;
    int pressure = 0, arriving=0, departing=0, slow=0;
    const int sx=cellX(self.position)-x, sy=cellY(self.position)-y;
    for (int i = 0; i < minerCount; ++i)
    {
        const Miner& m = miners[i];
        const int dx = x - m.jamHistory.X, dy = y - m.jamHistory.Y;
        if (m.jamFrame >= 0 && dx*dx + dy*dy <= 25)
        {
            const int age = lastFrame - m.jamFrame;
            int severity = m.jamSeverity > 1 ? 2 : 1;
            if (age >= 300) severity -= 1 + (age - 300) / 150;
            if (severity > 0) pressure += severity;
        }
        if (m.unit!=self.unit && (returnStage(m) || m.load>=1.0))
        {
            const int ax=cellX(m.position)-x, ay=cellY(m.position)-y;
            if (ax*ax+ay*ay<=25) ++departing;
        }
        if (m.unit == self.unit || m.load >= 1.0 || m.yieldCell ||
            m.pendingDockId >= 0 || returnStage(m)) continue;
        void* target = fleetIndex.target[i];
        if (!target) continue;
        int slot=fleetHash(target)&127;
        while (area.lookup[slot])
        {
            const int j=area.lookup[slot]-1;
            if (cells[j]!=target) { slot=(slot+1)&127; continue; }
            ++f.used;
            const int px=cellX(m.position)-x,py=cellY(m.position)-y;
            const int tx=px-(queue[j]%11-5),ty=py-(queue[j]/11-5);
            f.reserved += reservedDemand(m,tx*tx+ty*ty);
            if (m.status!=1)
            {
                ++arriving;
                if (m.lastAdvance && lastFrame-m.lastAdvance>45) ++slow;
            }
            if (px*px+py*py<=8 || (px*sx+py*sy>0 && tx*tx+ty*ty<36))
                f.edgeCost+=self.kind==Foehn?12:6;
            break;
        }
    }
    int entrances=0,interior=0;
    for (int dy=-1;dy<=1;++dy)
    for (int dx=-1;dx<=1;++dx)
    {
        if (!dx && !dy) continue;
        if (oreUnits(x+dx,y+dy)) ++interior;
        else if (cellAction(self.unit,x+dx,y+dy,MoveAction)) ++entrances;
    }
    f.edgeCost+=interior>=7?12:interior>=5?6:0;
    if (f.edgeCost>64) f.edgeCost=64;
    // Sample perimeter sectors, rather than treating a dense interior as a blocked field.
    int sectors=0;
    if (count>=6 && (arriving || f.used))
    {
        for (int dy=-1;dy<=1;++dy)
        for (int dx=-1;dx<=1;++dx)
        {
            if (!dx && !dy) continue;
            int k=1;
            while (k<5 && oreUnits(x+dx*k,y+dy*k)) ++k;
            if (cellAction(self.unit,x+dx*k,y+dy*k,MoveAction) ||
                oreUnits(x+dx*k,y+dy*k)) ++sectors;
        }
        if (sectors<=2) pressure+=2;
        else if (sectors<=4) ++pressure;
    }
    if (arriving>departing+2 && (slow || (entrances<=1 && interior<5))) ++pressure;
    if (slow>=2) ++pressure;
    f.capacity = spaceLimit(count, pressure >= 3 ? 50 : pressure == 2 ? 70 : pressure == 1 ? 90 : 100);
    return f;
}

// Scores are in 1/16 cells. Integer square root keeps the DLL free of CRT dependencies.
int distance16(int squared)
{
    int value = squared * 256, root = 0;
    for (int bit = 1 << 26; bit; bit >>= 2)
    {
        if (value >= root + bit) { value -= root + bit; root = (root >> 1) + bit; }
        else root >>= 1;
    }
    return root;
}

#include "Routes.inc"

int supplyPenalty(const Field& f, int need)
{
    const int available = f.supply - f.reserved;
    if (available >= need || need <= 0) return 0;
    // Fully reserved fields are a last resort, not peers of low-yield fields.
    if (available <= 0) return 24 * 16;
    const double missing = 1.0 - static_cast<double>(available) / need;
    return static_cast<int>(192.0 * missing * missing + 0.5);
}

int fieldScore(const Miner& m, const Field& f, int distance, bool recovery, int x, int y)
{
    if (f.used >= f.capacity) return NoOreDistance;
    int score = distance16(distance) + supplyPenalty(f, demand(m)) + f.edgeCost;
    if (recovery && lastFrame < m.avoidUntil)
    {
        const int dx = x - m.jam.X, dy = y - m.jam.Y;
        const int radius = m.jamCount == 1 ? 3 : 5;
        if (dx*dx + dy*dy <= radius*radius) score += 50 * 16;
    }
    return score;
}

bool considerOre(const Miner& miner, OreSearch& search, int dx, int dy)
{
    const int distance = dx*dx + dy*dy;
    if (search.recovery && distance > RecoveryRadius * RecoveryRadius) return true;
    if (search.distance!=NoOreDistance)
    {
        const int limit=search.distance+96;
        if (distance*256>=limit*limit) return true;
    }
    const int x = search.origin.X + dx, y = search.origin.Y + dy;
    if (!oreUnits(x,y) || !canHarvest(miner.unit, x, y)) return true;
    const int used = patchUse(miner, x, y);
    if (used < 0) return false;
    if (used >= fieldLimit) return true;
    --fieldBudget;
    const Field field = inspectField(miner, x, y);
    const int score = fieldScore(miner, field, distance, search.recovery, x, y);
    if (score>=NoOreDistance) return true;
    const int direct=distance16(distance);
    if (direct<search.nearestFree)
    {
        search.nearestFree=direct;
        search.closest={{static_cast<short>(x),static_cast<short>(y)},score};
    }
    shortlist(search,{static_cast<short>(x),static_cast<short>(y)},score);
    if (score >= search.distance) return true;
    search.distance = score;
    search.goal = {static_cast<short>(x), static_cast<short>(y)};
    return true;
}

bool retargetNearest(Miner& miner, int& budget)
{
    OreSearch& search = miner.nearest;
    if (search.ring < 0)
    {
        search.origin = {static_cast<short>(cellX(miner.position)),
                         static_cast<short>(cellY(miner.position))};
        search.ring = 0;
    }

    // The next ring's radius is a lower bound on every unvisited cell's distance.
    int allowance = OreSearchBudget / 4;
    int limit = (search.recovery || search.review || search.depleted) ? RecoveryRadius + 1 : MapSpan;
    const int ox=search.origin.X, oy=search.origin.Y;
    const int reachX=ox>=MapSpan/2 ? ox+1 : MapSpan-ox;
    const int reachY=oy>=MapSpan/2 ? oy+1 : MapSpan-oy;
    const int reach=reachX>reachY ? reachX : reachY;
    if (limit>reach) limit=reach;
    int probes=0;
    while (search.ring < limit && search.ring * 16 < search.distance + 96)
    {
        // Stop partway through a ring when either budget runs out. Do not skip cells.
        if (budget <= 0 || allowance <= 0 || fieldBudget <= 0 || ++probes>2048 || !probeBudget) return false;
        --probeBudget;
        const int r = search.ring;
        const int n = search.cursor;
        const bool horizontal = n < 4*r + 2;
        const int dx = horizontal ? n/2 - r : (n & 1) ? r : -r;
        const int dy = horizontal ? ((n & 1) ? r : -r) : (n - 4*r - 2)/2 + 1 - r;
        const bool inside=static_cast<unsigned>(ox+dx)<MapSpan && static_cast<unsigned>(oy+dy)<MapSpan;
        const bool empty=inside && knownEmpty(ox+dx,oy+dy);
        if (empty) { COUNT_PERF(skipped); }
        else if (inside)
        {
            COUNT_PERF(probes);
            if (!considerOre(miner, search, dx, dy)) return false;
        }
        ++search.cursor;
        if (search.cursor >= (r ? 8*r : 1)) { ++search.ring; search.cursor = 0; }
        if (!inside || empty) continue;
        --budget;
        --allowance;
    }
    if (search.options && dockCount)
    {
        if (routeBudget<=0 || fieldBudget<search.options+3) return false;
        --routeBudget;
        int best=NoOreDistance;
        const CellStruct from=gridOf(miner.position);
        for (int i=-1;i<search.options;++i)
        {
            const auto& c=i<0?search.closest:search.choices[i];
            const int x=c.pos.X,y=c.pos.Y;
            if (i>=0 && x==search.closest.pos.X && y==search.closest.pos.Y) continue;
            if (!canHarvest(miner.unit,x,y)) continue;
            const int used=patchUse(miner,x,y);
            if (used<0) return false;
            if (used>=fieldLimit) continue;
            --fieldBudget;
            const int dx=x-from.X,dy=y-from.Y;
            const int raw=fieldScore(miner,inspectField(miner,x,y),dx*dx+dy*dy,search.recovery,x,y);
            if (raw>=NoOreDistance) continue;
            int cost=roundTrip(miner,c.pos,raw,best);
            if (routesDeferred) return false;
            // Discourage long diversions only when a usable nearby alternative exists.
            const int excess=tileDistance(from,c.pos)-search.nearestFree-8*16;
            if (!search.recovery && excess>0) cost+=excess*2;
            if (cost<best)
            {
                best=cost;
                search.goal=c.pos;
                search.distance=raw;
            }
        }
        if (best==NoOreDistance)
        {
            // Never issue a stale command if another miner took the last free slot.
            search.pending=false;
            if (search.recovery && yieldAtOre(miner,lastFrame,from)) return true;
            if (!search.review) miner.waitUntil=lastFrame+60;
            return false;
        }
        search.origin=from;
    }
    if (search.distance == NoOreDistance)
    {
        search.pending = false;
        if (!search.review && !search.recovery && !search.depleted && miner.load==0.0)
        {
            miner.waitUntil=lastFrame+(15<<miner.misses);
            if (miner.misses<3) ++miner.misses;
            miner.sleepRevision=topologyRevision;
            if (lastFrame>=nextYieldFrame && lastFrame>=miner.parkedUntil &&
                (miner.mission==Guard || (miner.mission==Harvest && miner.status==4)))
            {
                const CellStruct at=gridOf(miner.position);
                CellStruct exit={};
                if (positions.crowded(miner,2,false) && findExit(miner,at,exit) && !hasOreAt(MapCell(exit.X,exit.Y)) &&
                    orderOnCell(miner,MISSION_MOVE,exit))
                {
                    miner.parking=MapCell(exit.X,exit.Y);
                    miner.parkedUntil=lastFrame+600;
                    nextYieldFrame=lastFrame+RetryFrames;
                    return true;
                }
            }
        }
        if (search.recovery)
        {
            miner.nextCheck = lastFrame + (miner.jamCount >= 4 ? stallFrames : 60);
            if (yieldAtOre(miner, lastFrame, search.origin)) return true;
            // An idle miner that stepped out of a depleted field may need a distant field.
            if (miner.mission == Guard && miner.fromHarvest)
                search = {{}, {}, -1, NoOreDistance, true};
            return false;
        }
        return false;
    }
    const CellStruct goal = search.goal;
    if (fieldBudget <= 0) return false;
    --fieldBudget;
    const int dx = goal.X - search.origin.X, dy = goal.Y - search.origin.Y;
    const int assigned = patchUse(miner, goal.X, goal.Y);
    if (assigned < 0) return false;
    const int live = assigned < fieldLimit && canHarvest(miner.unit, goal.X, goal.Y)
        ? fieldScore(miner, inspectField(miner, goal.X, goal.Y), dx*dx + dy*dy,
                     search.recovery, goal.X, goal.Y) : NoOreDistance;
    if (live == NoOreDistance || live > search.distance + 16)
    {
        search = {{}, {}, -1, NoOreDistance, true, search.recovery, 0,
                  search.review, search.depleted};
        return false;
    }
    if (search.review)
    {
        if (fieldBudget <= 0) return false;
        --fieldBudget;
        const int x = miner.assigned.X, y = miner.assigned.Y;
        const int used = patchUse(miner, x, y);
        if (used < 0) return false;
        const int ax = x - cellX(miner.position), ay = y - cellY(miner.position);
        const int bx = goal.X - cellX(miner.position), by = goal.Y - cellY(miner.position);
        const int old = used >= fieldLimit ? NoOreDistance :
            fieldScore(miner, inspectField(miner, x, y), ax*ax+ay*ay, false, x, y);
        const int revised = live - distance16(dx*dx+dy*dy) + distance16(bx*bx+by*by);
        const int oldTrip=dockCount ? roundTrip(miner,miner.assigned,old) : old;
        const int newTrip=dockCount ? roundTrip(miner,goal,revised) : revised;
        if (routesDeferred) return false;
        const int improvement=miner.kind==Epsilon?30:25;
        if (newTrip>=NoOreDistance || newTrip*100>oldTrip*(100-improvement))
        {
            search.pending = false;
            return false;
        }
    }
    void* destination = MapCell(goal.X, goal.Y);
    if (!search.recovery && mineStage(miner) && (miner.destination == destination ||
        (miner.status == 1 && cellX(miner.position) == goal.X && cellY(miner.position) == goal.Y)))
    {
        search.pending = false;
        return false;
    }
    if (!orderOnCell(miner, Harvest, goal)) return false;
    search.pending = false;
    miner.clearingUntil = 0;
#ifndef SA_HARVESTER_NO_LOG
    if (detailLog && search.review) ++miner.stats.changes;
#endif
    if (detailLog)
    {
        char message[96];
        wsprintfA(message, "harvester: nearest ore from (%d,%d) to (%d,%d)",
                  search.origin.X, search.origin.Y, goal.X, goal.Y);
        LogEvent(message);
    }
    return true;
}

bool resumeAfterClearing(Miner& miner, int frame)
{
    if (frame < miner.nextCheck) return false;
    const int x = cellX(miner.position), y = cellY(miner.position);
    const bool departed = x != miner.clearingOrigin.X || y != miner.clearingOrigin.Y;
    const CellStruct& exit = miner.clearingExit;
    const bool movingToExit = miner.mission == MISSION_MOVE && miner.destination &&
        miner.destination == MapCell(exit.X, exit.Y);
    if (!departed || occupiesDock(miner, true) || (!movingToExit && miner.mission != Guard))
        return false;
    if (nearestEnabled)
    {
        miner.clearingUntil = 0;
        miner.nearest = {{}, {}, -1, NoOreDistance, true};
        return false;
    }
    CellStruct goal = miner.clearingGoal;
    const bool hasOre = canHarvest(miner.unit, goal.X, goal.Y) ||
        findOreNear(miner.unit, x, y, nullptr, goal);
    const int used = hasOre ? patchUse(miner, goal.X, goal.Y) : -1;
    if (used < 0 || used >= fieldLimit || !orderOnCell(miner, Harvest, goal))
    {
        miner.nextCheck = frame + 15;
        return false;
    }
    miner.clearingUntil = 0;
    if (detailLog) LogEvent("harvester: resume after clearing dock");
    return true;
}

bool approaching(const Miner& miner, const Dock& dock)
{
    return returnStage(miner) && (miner.destination == dock.building ||
        miner.destination == dock.cell || (dock.queueCell && miner.destination == dock.queueCell));
}

void markApproaches(const Miner& miner)
{
    for (int i = 0; i < dockCount; ++i)
    {
        Dock& dock = docks[i];
        if (miner.pendingDockId == dock.id || approaching(miner, dock))
            claim(dock, miner.unit);
    }
}

// Never break a live queue. Only one stalled claimant may retry an empty dock.
void resolveStall(Dock& dock, int frame)
{
    if (!dock.multipleClaims || dock.unavailable || dock.occupant) return;
    const Miner* first = nullptr;
    int best = 0;
    for (int i = 0; i < minerCount; ++i)
    {
        const Miner& m = miners[i];
        if (m.pendingDockId == dock.id) return;
        if (!approaching(m, dock)) continue;
        if (m.protectedOrder || m.pendingDockId >= 0 || m.load != 1.0 ||
            frame - m.progressFrame < stallFrames) return;
        if ((dock.linked && dock.linked != m.unit) ||
            (dock.waiting && dock.waiting != m.unit)) continue;
        const int distance = cellDistance(m.position, dock.position);
        if (!first || distance < best || (distance == best && m.id < first->id))
        {
            first = &m;
            best = distance;
        }
    }
    if (first) dock.recoveryLeader = first->unit;
}
} // namespace

static void pollInternal();
void HarvesterPoll()
{
#ifdef SA_HARVESTER_NO_LOG
    pollInternal();
#else
    if (!detailLog) { pollInternal(); return; }
    static LARGE_INTEGER freq={};
    static unsigned count=0, generation=0;
    static int samplesUs[900];
    static double total=0, peak=0;
    LARGE_INTEGER start,end;
    if (!freq.QuadPart && !QueryPerformanceFrequency(&freq)) { pollInternal(); return; }
    const int previous=lastFrame;
    QueryPerformanceCounter(&start);
    pollInternal();
    QueryPerformanceCounter(&end);
    if (generation!=mapGeneration || lastFrame<0 || lastFrame<previous)
    { generation=mapGeneration; count=0; total=peak=0; }
    if (lastFrame<0 || lastFrame==previous) return;
    const double us=(end.QuadPart-start.QuadPart)*1000000.0/freq.QuadPart;
    total+=us;
    if (us>peak) peak=us;
    samplesUs[count]=static_cast<int>(us+0.5);
    if (++count==900)
    {
        // Select only the largest 46 samples for nearest-rank p95 and p99.
        for(int i=899;i>=854;--i)
        {
            int hi=0;
            for(int j=1;j<=i;++j) if(samplesUs[j]>samplesUs[hi]) hi=j;
            int tmp=samplesUs[i]; samplesUs[i]=samplesUs[hi]; samplesUs[hi]=tmp;
        }
        char line[512];
        wsprintfA(line,"perf frame=%d polls=900 avg_us=%d peak_us=%d p95_us=%d p99_us=%d miners=%d scans=%d probes=%d skipped=%d fields=%d hits=%d nodes=%d routes=%d cached=%d deferred=%d",
            lastFrame,static_cast<int>(total/count+0.5),static_cast<int>(peak+0.5),
            samplesUs[854],samplesUs[890],minerCount,perf.scans,perf.probes,perf.skipped,
            perf.fields,perf.hits,perf.nodes,perf.routes,perf.cached,perf.deferred);
        perf={};
        LogEvent(line);
        count=0; total=peak=0;
    }
#endif
}

static void pollInternal()
{
    if (!initialized) loadSettings();
    if (!fullEnabled && !clearEnabled && !nearestEnabled) return;
    const SessionMode mode = GameMode();
    const bool network = IsNetworkMatch(mode);
    const bool supported = mode == SessionMode::Campaign || mode == SessionMode::Skirmish ||
        (network && multiplayerEnabled);
    void* owner = *reinterpret_cast<void**>(ADDR_CURPLAYER);
    void* scenario = *reinterpret_cast<void**>(ADDR_SCENARIO);
    if (!supported || !PlausiblePointer(owner) || !scenario ||
        owner == *reinterpret_cast<void* const*>(ADDR_OBSERVER) ||
        (network && !read<unsigned char>(owner, OFF_HOUSE_HUMAN)) ||
        *reinterpret_cast<const int*>(ADDR_LOAD_PHASE) ||
        !*reinterpret_cast<const unsigned char*>(ADDR_SCEN_STARTED))
    {
        reset();
        return;
    }
    const int frame = *reinterpret_cast<const int*>(ADDR_FRAME);
    if (scenario != lastScenario || owner != lastOwner || frame < lastFrame) reset();
    if (frame == lastFrame || *reinterpret_cast<const int*>(ADDR_SPECIAL_DIALOG) ||
        *reinterpret_cast<const unsigned char*>(ADDR_PLANMODE)) return;
    lastScenario = scenario;
    lastOwner = owner;
    lastFrame = frame;

    void** units = nullptr;
    const int unitCount = VectorItems(ADDR_UNIT_ARR, &units);
    void** selection = nullptr;
    const int selectionCount = VectorItems(ADDR_CUR_OBJECTS, &selection);
    bool allTracked = true;
    const int visits=unitScan.begin(units,unitCount,10);
    for (int k=0;k<visits;++k)
    {
        COUNT_PERF(scans);
        const int i=unitScan.slot(k);
        void* unit = units[i];
        if (!Alive(unit) || read<unsigned>(unit, 0) != UnitVtable ||
            read<void*>(unit, OFF_OWNER) != owner) continue;
        void* type = read<void*>(unit, OFF_UNIT_TYPE);
        if (!PlausiblePointer(type) || !read<unsigned char>(type, OFF_TYPE_HARVESTER) ||
            read<int>(type, OFF_TYPE_STORAGE) <= 0) continue;
        unitScan.keep(i,unit);
        Miner* tracked = observe(unit, frame, selected(unit, selection, selectionCount));
        if (!tracked) allTracked = false;
        else if (!tracked->storage)
        {
            tracked->storage = read<int>(type, OFF_TYPE_STORAGE);
            tracked->lastAdvance=frame;
            tracked->kind=isType(type,"CMIN")?Allied:isType(type,"HARV")?Soviet:
                isType(type,"YMIN")?Epsilon:isType(type,"NMIN")?Foehn:Generic;
        }
    }
    for (int i = 0; i < minerCount;)
    {
        if (miners[i].seen == frame) ++i;
        else miners[i] = miners[--minerCount];
    }
    if (!allTracked || !minerCount || !collectDocks(owner)) return;
    fleetIndex.dirty=true;
    for (int i = 0; i < minerCount; ++i) markApproaches(miners[i]);
    if (clearEnabled)
        for (int i = 0; i < dockCount; ++i) resolveStall(docks[i], frame);

    int orders = 0;
    beginPatches();
    if (patchPending()) expandPatch();
    fieldBudget = 32;
    routeBudget = 2;
    int reviews = 4;
    int oreBudget = OreSearchBudget;
    const int start = firstMiner % minerCount;
    firstMiner = (start + 1) % minerCount;
    // Stable priority queues; rotate peers without consuming route nodes on reviews first.
    int head[6]={-1,-1,-1,-1,-1,-1}, next[256];
    for(int step=minerCount-1;step>=0;--step)
    {
        const int i=(start+step)%minerCount;
        const auto& m=miners[i];
        const int priority=m.load>=1.0 ? 0 :
            (m.clearingUntil || m.yieldCell || (m.nearest.pending && m.nearest.recovery) ||
             (clearEnabled && frame-m.progressFrame>=stallFrames && frame>=m.nextCheck && !m.nearest.pending)) ? 1 :
            (m.nearest.pending && m.nearest.depleted) ? 2 : m.misses ? 5 :
            (m.nearest.pending && !m.nearest.review) ? 3 : 4;
        next[i]=head[priority]; head[priority]=i;
    }
    for(int first:head)
    for(int i=first;i>=0 && orders<MaxOrdersPerFrame;i=next[i])
    {
        Miner& miner=miners[i];
#ifndef SA_HARVESTER_NO_LOG
        if (detailLog && frame%90==miner.id%90 && mineStage(miner) && miner.status==1 && fieldBudget>8)
        {
            --fieldBudget;
            miner.stats.workers+=1+inspectField(miner,cellX(miner.position),cellY(miner.position)).used;
            ++miner.stats.samples;
        }
#endif
        if (miner.nearest.pending && !miner.nearest.recovery && mineStage(miner) &&
            miner.status==1 && hasOreAt(MapCell(cellX(miner.position),cellY(miner.position))))
            miner.nearest.pending=false;
        // Free a blocked approach without discarding the rest of a long-range scan.
        if (miner.nearest.pending && !miner.nearest.recovery && !miner.nearest.review &&
            frame-miner.progressFrame>=stallFrames && clearEnabled && mineStage(miner) &&
            !miner.protectedOrder && miner.load<1.0 && miner.nearest.ring>RecoveryRadius &&
            frame>=miner.nextCheck && miner.nearest.options==0)
        {
            miner.nextCheck=frame+60;
            if (yieldAtOre(miner,frame,gridOf(miner.position)))
            {
                miner.progressFrame=frame;
                ++orders;
                continue;
            }
        }
        if (miner.load>0 || miner.protectedOrder || (mineStage(miner) && miner.status==1))
            miner.misses=0;
        if (miner.waitUntil)
        {
            if (miner.misses && !miner.protectedOrder && miner.sleepRevision!=topologyRevision)
            {
                miner.waitUntil=frame;
                miner.misses=0;
            }
            if (returnStage(miner) || miner.load>=1.0 || (mineStage(miner) && miner.status==1))
                miner.waitUntil=0;
            else if (miner.protectedOrder || frame<miner.waitUntil) continue;
            else
            {
                miner.waitUntil=0;
                miner.parking=nullptr;
                if (miner.mission==Guard || miner.mission==Harvest)
                    miner.nearest={{},{},-1,NoOreDistance,true};
            }
        }
        // Only reconsider our own en-route orders. Never displace a working or selected miner.
        if (nearestEnabled && reviews > 0 && fieldBudget > 0 && miner.managed &&
            !miner.protectedOrder && !miner.nearest.pending && frame >= miner.reviewAt &&
            mineStage(miner) && miner.status == 0 && miner.load < 1.0 &&
            miner.destination == MapCell(miner.assigned.X, miner.assigned.Y))
        {
            --reviews; --fieldBudget;
            miner.reviewAt = frame + 30;
            const int x = miner.assigned.X, y = miner.assigned.Y;
            const Field field = inspectField(miner, x, y);
            const bool overLimit = patchUse(miner, x, y) >= fieldLimit;
            if (overLimit || field.used >= field.capacity || field.supply - field.reserved < demand(miner))
            {
                miner.nearest = {{}, {}, -1, NoOreDistance, true, false, 0, true};
            }
        }
        if (miner.yieldCell)
        {
            if (miner.protectedOrder || miner.mission != Guard) continue;
            fleetIndex.dirty=true;
            miner.yieldCell = nullptr;
            miner.nearest = {{}, {}, -1, NoOreDistance, true, true};
        }
        if (!miner.protectedOrder && miner.nearest.pending && readyForNearest(miner))
        {
            if (retargetNearest(miner, oreBudget))
            {
                if (miner.nearest.recovery)
                {
                    miner.progressFrame = frame;
                    if (miner.attempts < 2) ++miner.attempts;
                }
                ++orders;
                continue;
            }
            if (miner.nearest.pending || miner.waitUntil) continue;
        }
        if (!dockCount || miner.protectedOrder || miner.pendingDockId >= 0) continue;
        if (miner.clearingUntil)
        {
            if (!miner.protectedOrder && resumeAfterClearing(miner, frame))
            {
                miner.nearest.pending = false;
                ++orders;
            }
            continue;
        }
        const int retryDelay = miner.attempts >= 2 ? 3 * stallFrames : stallFrames;
        const bool stalled = clearEnabled && frame >= miner.nextCheck &&
            frame - miner.progressFrame >= retryDelay;
        const bool lostOre = stalled && miner.mission == Guard && miner.fromHarvest &&
            read<unsigned char>(miner.unit, OFF_TECH_USELESS);
        bool sent = false;
        if (miner.load == 1.0)
        {
            const bool startFull = fullEnabled && miner.fullPending && mineStage(miner) &&
                frame >= miner.fullRetryFrame;
            const bool recoverFull = stalled && (miner.mission == Harvest ||
                returnStage(miner) || lostOre) && !occupiesDock(miner, false);
            if (startFull || recoverFull)
            {
                sent = dispatchFull(miner, frame, recoverFull);
                miner.fullRetryFrame = frame + RetryFrames;
            }
        }
        else if (stalled)
        {
            const bool waitingForOre = miner.mission == Harvest && miner.status == 4;
            const bool emptyBlocker = miner.load == 0.0 && occupiesDock(miner, true) &&
                (returnStage(miner) || miner.mission == Harvest ||
                 (miner.mission == Guard && miner.fromHarvest));
            if (emptyBlocker) sent = clearDock(miner, frame);
            else if (mineStage(miner) || waitingForOre || lostOre)
                sent = recoverField(miner, frame);
        }
        if (sent)
        {
            ++orders;
            if (miner.attempts < 2) ++miner.attempts;
            miner.progressFrame = frame;
        }
        else if (stalled)
        {
            // Revisit a blocked dock or a newly regenerated ore field without scanning every frame.
            miner.nextCheck = frame + RetryFrames;
        }
    }
}
