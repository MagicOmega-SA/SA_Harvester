// Match pointer identity only: a destination may not be a cell.
unsigned fleetHash(void* cell)
{
    unsigned n=reinterpret_cast<ULONG_PTR>(cell)>>2;
    return (n*2654435761u)>>23;
}
struct FleetIndex
{
    int heads[512], next[256], frame;
    void* target[256];
    unsigned generation,epoch;
    bool dirty;
    void ensure()
    {
        if(!dirty && generation==mapGeneration && frame==lastFrame) return;
        generation=mapGeneration; frame=lastFrame; dirty=false; ++epoch;
        for(int& head:heads) head=-1;
        // Preserve original miner order, including manual claim tie breaks.
        for(int i=minerCount-1;i>=0;--i)
        {
            const Miner& m=miners[i];
            target[i]=assignedCell(m);
            void* cell=m.oreClaim ? m.oreClaim : m.destination;
            if(!cell) continue;
            int& head=heads[fleetHash(cell)];
            next[i]=head; head=i;
        }
    }
    int first(void* cell) { ensure(); return heads[fleetHash(cell)]; }
};
FleetIndex fleetIndex;

// Positions are immutable during a poll; issuing an order changes claims, not position.
struct Positions
{
    unsigned generation;
    int frame,heads[256],next[256];
    static int bucket(int x,int y) { return (x&15)+16*(y&15); }
    bool crowded(const Miner& self,int squared,bool miningOnly)
    {
        if(generation!=mapGeneration || frame!=lastFrame)
        {
            frame=lastFrame; generation=mapGeneration;
            for(int& h:heads) h=-1;
            for(int i=0;i<minerCount;++i)
            {
                const auto& pos=miners[i].position;
                int& h=heads[bucket(cellX(pos)>>4,cellY(pos)>>4)];
                next[i]=h; h=i;
            }
        }
        const int x=cellX(self.position),y=cellY(self.position);
        const int radius=squared<=2?1:2;
        for(int v=(y-radius)>>4;v<=((y+radius)>>4);++v)
        for(int u=(x-radius)>>4;u<=((x+radius)>>4);++u)
        for(int i=heads[bucket(u,v)];i>=0;i=next[i])
        {
            const auto& m=miners[i];
            if(m.unit!=self.unit && (!miningOnly || mineStage(m)) &&
               cellDistance(m.position,self.position)<=squared) return true;
        }
        return false;
    }
};
Positions positions;
