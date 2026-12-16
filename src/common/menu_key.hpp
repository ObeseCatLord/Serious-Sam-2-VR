#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

// A menu drawn over black without the world behind it (MenuKeyed): the black
// around it becomes transparent so the world shows through. Only the black
// connected to the image's edge is keyed; black inside the menu (text outlines,
// borders, shadows) stays opaque. Keying every dark pixel let the world through
// them. Pixels are 32-bit B,G,R,A; alpha is written 0 (keyed) or 255.
namespace ss2vr {
inline void keyEdgeBlack(uint8_t *bgra, uint32_t width, uint32_t height, uint8_t threshold = 12) {
    if (!bgra || !width || !height) return;
    const size_t count = size_t(width) * height;
    for (size_t i = 0; i < count; ++i) bgra[i * 4 + 3] = 255;
    const auto dark = [&](size_t i) {
        const uint8_t *p = bgra + i * 4;
        return p[0] < threshold && p[1] < threshold && p[2] < threshold;
    };
    // Flood contiguous runs once. Large black margins need one entry per
    // scanline instead of one push, pop and division per transparent pixel.
    struct Span {uint32_t y,left,right;};
    thread_local std::vector<Span> stack;
    stack.clear();
    auto scan=[&](uint32_t y,uint32_t start,uint32_t end) {
        const size_t row=size_t(y)*width;
        auto unseen=[&](uint32_t x){return bgra[4*(row+x)+3] && dark(row+x);};
        for(uint32_t x=start;x<end;) {
            if(!unseen(x)){++x;continue;}
            uint32_t left=x;
            while(left && unseen(left-1))--left;
            x=left;
            do {bgra[4*(row+x)+3]=0;++x;} while(x<width && unseen(x));
            stack.push_back({y,left,x});
        }
    };
    scan(0,0,width);
    if(height>1)scan(height-1,0,width);
    for(uint32_t y=1;y+1<height;++y) {
        scan(y,0,1);
        scan(y,width-1,width);
    }
    while(!stack.empty()){
        const auto s=stack.back();stack.pop_back();
        if(s.y)scan(s.y-1,s.left,s.right);
        if(s.y+1<height)scan(s.y+1,s.left,s.right);
    }
}
} // namespace ss2vr
