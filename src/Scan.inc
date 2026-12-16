// Never dereference a cached pointer. Validate slots against the live vector first.
template<int N> struct Scan
{
    int slots[N], size, total, due;
    void* objects[N];
    unsigned generation;
    bool full;
    int begin(void** items,int count,int interval)
    {
        full=generation!=mapGeneration || total!=count || lastFrame>=due;
        for(int i=0;!full && i<size;++i)
            if(items[slots[i]]!=objects[i]) full=true;
        if(!full) return size;
        generation=mapGeneration;
        total=count; size=0; due=lastFrame+interval;
        return count;
    }
    int slot(int i) const { return full ? i : slots[i]; }
    void keep(int index,void* object)
    {
        if(!full) return;
        if(size==N) { due=lastFrame; return; }
        slots[size]=index;
        objects[size++]=object;
    }
};
Scan<256> unitScan;
Scan<128> buildingScan;
