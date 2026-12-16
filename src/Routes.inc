// Included inside Harvester.cpp's private namespace. Costs use 16 units per tile.
int tileDistance(CellStruct a, CellStruct b)
{
    const int dx = a.X-b.X, dy = a.Y-b.Y;
    return distance16(dx*dx+dy*dy);
}
CellStruct gridOf(const WorldCoord& p)
{
    return {static_cast<short>(cellX(p)),static_cast<short>(cellY(p))};
}

struct TerrainSample { unsigned generation; int key, frame, kind, height; bool open; };
TerrainSample terrain[4096];
bool walkable(const Miner& m, int x, int y, int& height)
{
    if (x < 0 || y < 0 || x >= MapSpan || y >= MapSpan) return false;
    const int key = y*MapSpan+x;
    TerrainSample& s = terrain[(y*131+x)&4095];
    if (s.generation != mapGeneration || s.key != key || s.kind != m.kind ||
        lastFrame - s.frame >= 15)
    {
        using Hidden = bool (__attribute__((thiscall)) *)(void*);
        using Building = void* (__attribute__((thiscall)) *)(void*);
        void* c = MapCell(x,y);
        int z = 0;
        const bool open = c && (!IsNetworkMatch(GameMode()) ||
            !reinterpret_cast<Hidden>(FN_CELL_IS_SHROUDED)(c)) &&
            !reinterpret_cast<Building>(FN_CELL_GET_BUILDING)(c) && CellFloor(x,y,&z) &&
            (hasOreAt(c) || cellAction(m.unit,x,y,MoveAction));
        s = {mapGeneration,key,lastFrame,m.kind,z,open};
    }
    height = s.height;
    return s.open;
}

// Bounded eight-way A*. An unfinished search is an estimate, never an order to move.
struct Step { int x,y,z,g,h,parent; };
Step steps[512];
int lookup[1024], stamps[1024];
unsigned routeSerial;
struct RouteSample { unsigned generation; int start, end, kind, frame, cost; };
RouteSample routes[2048];
RouteSample& routeSlot(int a,int b,int kind)
{
    return routes[(a*37+b*19+(a/MapSpan)*97+(b/MapSpan)*7+kind*53)&2047];
}

// Indexed heap: a better path decreases an existing key instead of appending duplicates.
int heap[512], heapPos[512], heapCount;
bool precedes(int a,int b)
{
    const Step& u=steps[a];
    const Step& v=steps[b];
    const int delta=u.g+u.h-v.g-v.h;
    return delta ? delta<0 : (u.h!=v.h ? u.h<v.h : a<b);
}
void setHeap(int slot,int id)
{
    heap[slot]=id;
    heapPos[id]=slot;
}
void promote(int id)
{
    int i=heapPos[id];
    if (i<0) i=heapCount++;
    while (i>0)
    {
        const int parent=(i-1)/2;
        if (!precedes(id,heap[parent])) break;
        setHeap(i,heap[parent]);
        i=parent;
    }
    setHeap(i,id);
}
int popStep()
{
    const int id=heap[0], tail=heap[--heapCount];
    heapPos[id]=-1;
    if (!heapCount) return id;
    int i=0;
    while (2*i+1<heapCount)
    {
        int child=2*i+1;
        if (child+1<heapCount && precedes(heap[child+1],heap[child])) ++child;
        if (!precedes(heap[child],tail)) break;
        setHeap(i,heap[child]);
        i=child;
    }
    setHeap(i,tail);
    return id;
}
int octile(int x,int y)
{
    if (x<0) x=-x;
    if (y<0) y=-y;
    return x>y ? 16*x+7*y : 16*y+7*x;
}
// Only one search can exhaust the global node budget. Keep that frontier
// separately so intervening searches do not clobber it. Never retain objects.
struct Frontier
{
    unsigned generation;
    CellStruct from,goal;
    int kind,frame,count,pass,size;
    Step nodes[512];
    int open[512];
};
Frontier saved;
int estimateRoute(const Miner& m, CellStruct from, CellStruct goal)
{
    const int direct = tileDistance(from,goal);
    if (!direct) return 0;
    int z = 0;
    if (!CellFloor(from.X,from.Y,&z)) return direct+128;
    if (++routeSerial >= 0x7fffffffu)
    {
        for (int& stamp : stamps) stamp=0;
        routeSerial=1;
    }
    const int serial = static_cast<int>(routeSerial);
    int count=1, lower=direct;
    steps[0]={from.X,from.Y,z,0,octile(from.X-goal.X,from.Y-goal.Y),-1};
    heapCount=0;
    heapPos[0]=-1;
    promote(0);
    const int origin=(from.X+from.Y*131)&1023;
    lookup[origin]=0; stamps[origin]=serial;
    int pass=0;
    if(saved.generation==mapGeneration && saved.kind==m.kind &&
       saved.from.X==from.X && saved.from.Y==from.Y &&
       saved.goal.X==goal.X && saved.goal.Y==goal.Y && lastFrame-saved.frame<15)
    {
        pass=saved.pass;
        count=saved.count;
        for(int i=0;i<count;++i)
        {
            steps[i]=saved.nodes[i]; heapPos[i]=-1;
            if(!i) continue;
            int slot=(steps[i].x+steps[i].y*131)&1023;
            while(stamps[slot]==serial) slot=(slot+1)&1023;
            stamps[slot]=serial; lookup[slot]=i;
        }
        heapCount=saved.size;
        for(int i=0;i<heapCount;++i) setHeap(i,saved.open[i]);
        saved.generation=0;
    }
    for (; pass<128; ++pass)
    {
        if (!heapCount) return NoOreDistance;
        const int current=popStep();
        const Step& n=steps[current];
        if (!n.h)
        {
            // Only solved paths can supply exact suffixes to following vehicles.
            const int end=goal.X+MapSpan*goal.Y;
            for (int i=n.parent; i>0; i=steps[i].parent)
            {
                const int start=steps[i].x+MapSpan*steps[i].y;
                routeSlot(start,end,m.kind)={mapGeneration,start,end,m.kind,lastFrame,n.g-steps[i].g};
            }
            return n.g;
        }
        if (!nodeBudget)
        {
            if(!routesDeferred)
            {
                promote(current);
                saved.generation=mapGeneration; saved.frame=lastFrame;
                saved.from=from; saved.goal=goal; saved.kind=m.kind;
                saved.count=count; saved.pass=pass; saved.size=heapCount;
                for(int i=0;i<count;++i) saved.nodes[i]=steps[i];
                for(int i=0;i<heapCount;++i) saved.open[i]=heap[i];
            }
            COUNT_PERF(deferred);
            routesDeferred=true;
            return NoOreDistance;
        }
        COUNT_PERF(nodes);
        --nodeBudget;
        lower=n.g+n.h;
        for (int dy=-1;dy<=1;++dy)
        for (int dx=-1;dx<=1;++dx)
        {
            if (!dx && !dy) continue;
            const int x=n.x+dx, y=n.y+dy;
            int slot=(x+y*131)&1023;
            while (stamps[slot]==serial &&
                (steps[lookup[slot]].x!=x || steps[lookup[slot]].y!=y)) slot=(slot+1)&1023;
            const int g=n.g+(dx && dy ? 23 : 16);
            if (stamps[slot]==serial && steps[lookup[slot]].g<=g) continue;
            int h=0,side=0;
            const bool end=x==goal.X && y==goal.Y;
            if (end ? !CellFloor(x,y,&h) : !walkable(m,x,y,h)) continue;
            if (h-n.z>128 || n.z-h>128) continue;
            if (dx && dy && (!walkable(m,n.x+dx,n.y,side) ||
                             !walkable(m,n.x,n.y+dy,side))) continue;
            if (stamps[slot]!=serial)
            {
                if (count==512) return lower+64;
                stamps[slot]=serial; heapPos[count]=-1; lookup[slot]=count++;
            }
            const int ax=x-goal.X, ay=y-goal.Y;
            steps[lookup[slot]]={x,y,h,g,octile(ax,ay),current};
            promote(lookup[slot]);
        }
    }
    return lower+64;
}

int routeCost(const Miner& m, CellStruct from, CellStruct goal)
{
    const int a=from.X+MapSpan*from.Y, b=goal.X+MapSpan*goal.Y;
    COUNT_PERF(routes);
    RouteSample& r=routeSlot(a,b,m.kind);
    if (r.generation!=mapGeneration || r.start!=a || r.end!=b ||
        r.kind!=m.kind || lastFrame-r.frame>=15)
    {
        const int cost=estimateRoute(m,from,goal);
        if (routesDeferred) return NoOreDistance;
        r={mapGeneration,a,b,m.kind,lastFrame,cost};
    }
    else { COUNT_PERF(cached); }
    return r.cost;
}

int queueCost(const Miner& m,const Dock& d)
{
    int waiting=(d.occupant && d.occupant!=m.unit) ? 1 : 0;
    if (d.waiting && d.waiting!=m.unit) ++waiting;
    if (d.claimant && d.claimant!=m.unit && d.claimant!=d.occupant && d.claimant!=d.waiting) ++waiting;
    if (d.multipleClaims) ++waiting;
    return waiting*(m.kind==Allied ? 56 : m.kind==Foehn ? 48 : 32);
}

int roundTrip(const Miner& m,CellStruct target,int base,int ceiling=NoOreDistance)
{
    if (base>=NoOreDistance) return NoOreDistance;
    const CellStruct from=gridOf(m.position);
    // Even a zero-cost return cannot beat the incumbent below these bounds.
    const int harvest=demand(m)*m.harvestTicks/8;
    const int travelWeight=m.kind==Soviet ? 18 : m.kind==Epsilon ? 17 : 16;
    const int direct=tileDistance(from,target);
    const int fixed=base-direct+harvest;
    if(fixed+direct*travelWeight/16>=ceiling) return NoOreDistance;
    const int outbound=routeCost(m,from,target);
    if (outbound>=NoOreDistance || fixed+outbound*travelWeight/16>=ceiling) return NoOreDistance;
    int back=NoOreDistance;
    const Dock* closest=nullptr;
    int range=NoOreDistance;
    for(int i=0;i<dockCount;++i)
    {
        const Dock& d=docks[i];
        const int r=tileDistance(target,gridOf(d.position));
        if (d.unavailable || r>=range || !compatible(m,d) || !sameZone(m.unit,d.position)) continue;
        closest=&d;range=r;
    }
    if (closest)
    {
        for(int i=0;i<dockCount;++i)
        {
            const Dock& d=docks[i];
            if (d.unavailable || cellDistance(closest->position,d.position)>
                DockDiversionRadius*DockDiversionRadius ||
                !compatible(m,d) || !sameZone(m.unit,d.position)) continue;
            const int wait=queueCost(m,d);
            // Octile distance is a lower bound even before checking obstacles.
            const CellStruct end=gridOf(d.position);
            if (wait+(m.kind==Allied ? 16 : octile(target.X-end.X,target.Y-end.Y))>=back) continue;
            const int travel=m.kind==Allied ? 16 : routeCost(m,target,gridOf(d.position));
            if (travel+wait<back) back=travel+wait;
        }
        if (back==NoOreDistance) return NoOreDistance;
    }
    else back=0;
    return fixed+(outbound+back)*travelWeight/16;
}

void shortlist(OreSearch& s, CellStruct pos, int score)
{
    // Keep distinct approaches instead of four adjacent cells on the same edge.
    int replace=-1;
    for (int i=0;i<s.options;++i)
        if (tileDistance(pos,s.choices[i].pos)<48) {replace=i;break;}
    if (replace<0 && s.options<4) replace=s.options++;
    else
    {
        if (replace<0)
        {
            replace=0;
            for(int i=1;i<4;++i) if(s.choices[i].score>s.choices[replace].score) replace=i;
        }
        if (score>=s.choices[replace].score) return;
    }
    s.choices[replace]={pos,score};
}
