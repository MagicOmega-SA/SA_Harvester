// Direct addressing avoids evicting fresh samples during overlapping ring scans.
struct OreSample { unsigned generation; int frame, units; };
OreSample samples[MapSpan*MapSpan];
struct Block
{
    unsigned revision;
    struct Row { unsigned generation; int start; unsigned short empty; } rows[16];
};
Block blocks[32][32];
void changedBlock(int x,int y)
{
    blocks[y>>4][x>>4].revision=++topologyRevision;
}
unsigned areaRevision(int x,int y)
{
    // A radius-five window touches at most four blocks.
    int left=x<5?0:(x-5)>>4, right=x+5>=MapSpan?31:(x+5)>>4;
    int top=y<5?0:(y-5)>>4, bottom=y+5>=MapSpan?31:(y+5)>>4;
    unsigned latest=0;
    for(int j=top;j<=bottom;++j)
        for(int i=left;i<=right;++i)
            if(blocks[j][i].revision>latest) latest=blocks[j][i].revision;
    return latest;
}
void rememberOre(int x,int y,int units)
{
    auto& row=blocks[y>>4][x>>4].rows[y&15];
    if(row.generation!=mapGeneration || lastFrame-row.start>=15)
        row={mapGeneration,lastFrame,0};
    if(units) row.empty&=~(1u<<(x&15));
    else row.empty|=1u<<(x&15);
}
bool knownEmpty(int x,int y)
{
    const auto& row=blocks[y>>4][x>>4].rows[y&15];
    return row.generation==mapGeneration && lastFrame-row.start<15 && (row.empty&(1u<<(x&15)));
}
