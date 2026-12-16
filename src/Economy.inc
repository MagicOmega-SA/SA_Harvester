#ifndef SA_HARVESTER_NO_LOG
void recordEconomy(Miner& m,int frame,double load,const WorldCoord& pos)
{
    if (!detailLog) return;
    auto& a=m.stats;
    if (!a.start) { a.start=frame; a.clock=GetTickCount(); }
    const bool moved=pos.x!=m.position.x || pos.y!=m.position.y;
    if (!m.load && moved) ++a.empty;
    if (returnStage(m) && m.load>0 && !moved && load==m.load && m.mission!=MISSION_UNLOAD)
        for(int i=0;i<dockCount;++i)
            if (cellDistance(m.position,docks[i].position)<=9) {++a.wait;break;}
    if (load>m.load)
    {
        if (!a.fillStart) a.fillStart=frame;
        if (load>=1.0) {a.fill+=frame-a.fillStart; ++a.fills; a.fillStart=0;}
    }
    if (load<m.load && returnStage(m))
    {
        a.amount+=static_cast<int>((m.load-load)*m.storage*100+0.5);
        if (load==0)
        {
            if (a.lastTrip) {a.cycle+=frame-a.lastTrip; ++a.cycles;}
            a.lastTrip=frame; ++a.trips; a.fillStart=0;
        }
    }
    if (a.recovering && (load!=m.load || frame-a.recovering>stallFrames*2))
    {
        if (load!=m.load) ++a.recovered;
        a.recovering=0;
    }
    if (frame-a.report<900) return;
    a.report=frame;
    const DWORD elapsed=GetTickCount()-a.clock;
    const int rate=elapsed ? static_cast<int>(a.amount*600.0/elapsed) : 0;
    char line[384];
    wsprintfA(line,"economy id=%d frame=%d trips=%d cargo_x100=%d units_per_min=%d fill_frames=%d cycle_frames=%d wait_per_trip=%d empty_move_pct=%d stalls=%d recovered=%d reroutes=%d mean_workers_x10=%d",
        m.id,frame,a.trips,a.amount,rate,a.fills?a.fill/a.fills:0,a.cycles?a.cycle/a.cycles:0,
        a.trips?a.wait/a.trips:0,100*a.empty/(frame-a.start+1),a.stalls,a.recovered,a.changes,
        a.samples?10*a.workers/a.samples:0);
    LogEvent(line);
}
#endif
