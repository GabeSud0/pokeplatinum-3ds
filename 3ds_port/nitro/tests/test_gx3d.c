/*
 * No copyrighted game data. Geometry commands use the original ARM9 G3_*
 * API (or the exact packed FIFO bytes), then validate the exported scene and
 * the PC reference renderer independently of the 3DS GPU.
 */
#include <nitro.h>
#include <nitro_port.h>
#include <nitro_port_gx3d.h>
#include <nitro_port_gx3d_vertex.h>
#include <nitro_port_shadow.h>
#include <nitro_port_shademap.h>
#include <nitro_port_wide.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <semaphore.h>

extern unsigned char NitroPort_IoReg[];
extern unsigned char NitroPort_LcdcVram[];
static int checks, failures;
static uint16_t pixels[256*192];
static uint32_t depths[256*192];
#define CHECK(x) do { checks++; if(!(x)){ failures++; \
    printf("FAIL %s:%d: %s\n",__FILE__,__LINE__,#x); } } while(0)
#define RGB(r,g,b) ((uint16_t)((r)|((g)<<5)|((b)<<10)))
#define ONE 4096
static uint32_t word2(int16_t x,int16_t y)
{
    return (uint16_t)x|((uint32_t)(uint16_t)y<<16);
}
static int32_t read32(unsigned offset)
{
    int32_t n;
    memcpy(&n,NitroPort_IoReg+offset,sizeof(n));
    return n;
}
static void write32(unsigned offset,uint32_t value)
{
    memcpy(NitroPort_IoReg+offset,&value,sizeof(value));
}
static void reset_geometry(void)
{
    NitroPort_Gx3dReset();
    /* G3X_Init configures the real DS rear-plane depth as 0x7FFF.
     * Do the same here; reset_geometry tests geometry, not G3X_Init. */
    NitroPort_IoReg[0x354]=0xff;
    NitroPort_IoReg[0x355]=0x7f;
    NitroPort_GxDirectWrite(0x10,0); /* projection */
    NitroPort_GxDirectWrite(0x15,0);
    NitroPort_GxDirectWrite(0x10,2); /* position + vector */
    NitroPort_GxDirectWrite(0x15,0);
    NitroPort_GxDirectWrite(0x60,0xbfFF0000u); /* viewport 0,0 to 255,191 */
    NitroPort_GxDirectWrite(0x29,(3u<<6)|(31u<<16));
    NitroPort_GxDirectWrite(0x20,0x7fff);
    NitroPort_GxDirectWrite(0x2a,0); /* no texture */
    NitroPort_GxDirectWrite(0x2b,0);
}
static void vertex(int x,int y,int z)
{
    NitroPort_GxDirectWrite(0x23,word2((int16_t)x,(int16_t)y));
    NitroPort_GxDirectWrite(0x23,(uint16_t)z);
}
static void triangle(int z,uint16_t color)
{
    NitroPort_GxDirectWrite(0x20,color);
    NitroPort_GxDirectWrite(0x40,0);
    vertex(-3000,-3000,z);
    vertex(3000,-3000,z);
    vertex(0,3000,z);
    NitroPort_GxDirectWrite(0x41,0);
}
static void quad(int z,uint16_t color)
{
    NitroPort_GxDirectWrite(0x20,color);
    NitroPort_GxDirectWrite(0x40,1); /* quads */
    vertex(-3000,-3000,z);
    vertex(3000,-3000,z);
    vertex(3000,3000,z);
    vertex(-3000,3000,z);
    NitroPort_GxDirectWrite(0x41,0);
}
static void swap(void){NitroPort_GxDirectWrite(0x50,0);}
/* The clip / vector matrix results, read as the SDK reads them (the port
 * brings the registers up to date then, not after every matrix command). */
static int32_t clip_result(int i)
{
    MtxFx44 m;
    CHECK(G3X_GetClipMtx(&m)==0);
    return ((const fx32 *)&m)[i];
}
static int32_t vec_result(int i)
{
    MtxFx33 m;
    CHECK(G3X_GetVectorMtx(&m)==0);
    return ((const fx32 *)&m)[i];
}
static void test_matrices(void)
{
    reset_geometry();
    NitroPort_GxDirectWrite(0x10,2);
    G3_Translate(ONE,0,0);
    NitroPort_Gx3dRefreshStatus();
    CHECK(clip_result(12)==ONE); /* clip matrix's translation */
    G3_PushMtx();
    G3_Translate(2*ONE,0,0);
    NitroPort_Gx3dRefreshStatus();
    CHECK(clip_result(12)==3*ONE);
    CHECK(((uint32_t)read32(0x600)>>8&31)==1);
    G3_PopMtx(1);
    NitroPort_Gx3dRefreshStatus();
    CHECK(clip_result(12)==ONE);
    CHECK(((uint32_t)read32(0x600)>>8&31)==0);
    G3_StoreMtx(2);
    G3_Translate(2*ONE,0,0);
    G3_RestoreMtx(2);
    NitroPort_Gx3dRefreshStatus();
    CHECK(clip_result(12)==ONE);
    /* Projection stack has only one entry; overflowing sets GXSTAT bit15. */
    G3_MtxMode(GX_MTXMODE_PROJECTION);
    G3_PushMtx();G3_PushMtx();
    NitroPort_Gx3dRefreshStatus();
    CHECK((read32(0x600)&0x8000)!=0);
    G3X_ResetMtxStackOverflow();
    NitroPort_Gx3dRefreshStatus();
    CHECK((read32(0x600)&0x8000)==0);

    reset_geometry();
    G3_Scale(2*ONE,3*ONE,ONE);
    NitroPort_Gx3dRefreshStatus();
    CHECK(clip_result(0)==2*ONE);
    CHECK(clip_result(5)==3*ONE);
    /* Matrix mode 2 excludes scale from the directional matrix. */
    CHECK(vec_result(0)==ONE);

    /* Multiplies go on the left: Current = Parameter x Current (GBATEK).
     * A model's scale after a camera that moves things by 5 doesn't scale
     * the camera's move (NNS draws camera, then each model's transform). */
    reset_geometry();
    NitroPort_GxDirectWrite(0x10,2);
    G3_Translate(5*ONE,0,0);
    G3_Scale(2*ONE,ONE,ONE);
    NitroPort_Gx3dRefreshStatus();
    CHECK(clip_result(12)==5*ONE);
    CHECK(clip_result(0)==2*ONE);
    /* ... and a model's move after a camera rotation is rotated: a 90
     * degree turn about Z (x -> y) then a move of 3 along x moves along x
     * first, then turns: the result moves along y. */
    reset_geometry();
    NitroPort_GxDirectWrite(0x10,2);
    {
        MtxFx43 turn;
        MTX_Identity43(&turn);
        turn._00=0; turn._01=ONE; turn._10=-ONE; turn._11=0;
        G3_MultMtx43(&turn);
    }
    G3_Translate(3*ONE,0,0);
    NitroPort_Gx3dRefreshStatus();
    CHECK(clip_result(12)==0);
    CHECK(clip_result(13)==3*ONE);
}
static void test_vtx_diff(void)
{
    /* VTX_DIFF adds 10-bit signed differences in 1/4096 units (as the SDK's
     * GX_VTXDIFF_MAX = 0x1ff fx32 says): after VTX_16 (100, 200, 300) a
     * diff of (+511, -512, -1) gives (611, -312, 299). */
    const NitroGx3dScene *scene;
    reset_geometry();
    NitroPort_GxDirectWrite(0x40,0);
    vertex(100,200,300);
    NitroPort_GxDirectWrite(0x28,(511u&0x3ffu)|((uint32_t)(-512&0x3ff)<<10)|((uint32_t)(-1&0x3ff)<<20));
    vertex(0,3000,0);
    NitroPort_GxDirectWrite(0x41,0);
    swap();
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==1);
    if(scene->count){
        const NitroGx3dTriangle *t=&scene->triangles[0];
        int k,found=0;
        for(k=0;k<3;k++)
            if(t->v[k].clip[0]==611 && t->v[k].clip[1]==-312 && t->v[k].clip[2]==299)found=1;
        CHECK(found);
    }
}
static void test_packed_fifo(void)
{
    const NitroGx3dScene *scene;
    reset_geometry();
    /* Packed command IDs: mode, identity, begin, NOP. */
    NitroPort_GxFifoWord(0x00401510u);
    NitroPort_GxFifoWord(1); /* position matrix */
    NitroPort_GxFifoWord(0); /* triangles */
    NitroPort_GxFifoWord(0x00232323u); /* three VTX_16 */
    NitroPort_GxFifoWord(word2(-3000,-3000));
    NitroPort_GxFifoWord(0);
    NitroPort_GxFifoWord(word2(3000,-3000));
    NitroPort_GxFifoWord(0);
    NitroPort_GxFifoWord(word2(0,3000));
    NitroPort_GxFifoWord(0);
    NitroPort_GxFifoWord(0x00000050u);
    NitroPort_GxFifoWord(0);
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==1);
    CHECK(scene->triangles[0].v[0].clip[0]==-3000);
    CHECK((read32(0x600)&(3u<<25))==(3u<<25));
}
static void test_triangles_and_depth(void)
{
    const NitroGx3dScene *scene;
    reset_geometry();
    triangle(1200,RGB(31,0,0));
    triangle(-1200,RGB(0,31,0));
    swap();
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==2);
    NitroPort_Gx3dRasterize(pixels,depths);
    CHECK((pixels[96*256+128]&0x7fff)==RGB(0,31,0));
    CHECK((pixels[0]&0x8000)==0); /* transparent CLEAR_COLOR by default */
    CHECK(depths[96*256+128]!=depths[0]);
}
static void test_culling(void)
{
    reset_geometry();
    NitroPort_GxDirectWrite(0x29,(0u<<6)|(31u<<16));
    triangle(0,RGB(31,0,0));
    swap();
    CHECK(NitroPort_Gx3dScene()->count==0);
    reset_geometry();
    NitroPort_GxDirectWrite(0x29,(3u<<6)|(31u<<16));
    triangle(0,RGB(31,0,0));
    swap();
    CHECK(NitroPort_Gx3dScene()->count==1);
}
static void test_textures(void)
{
    uint32_t fmt4=(4u<<26); /* indexed 8x8, 256-colour palette */
    unsigned i;
    reset_geometry();
    /* VRAM bank A as texture slot 0, E as palette bank 0. */
    NitroPort_IoReg[0x240]=0x83;
    NitroPort_IoReg[0x244]=0x83;
    memset(NitroPort_LcdcVram,0,0x200);
    for(i=0;i<64;i++)NitroPort_LcdcVram[i]=1;
    NitroPort_LcdcVram[0x80000+2]=31;
    NitroPort_LcdcVram[0x80000+3]=0;
    NitroPort_GxDirectWrite(0x2a,fmt4);
    quad(0,RGB(31,31,31));
    swap();
    CHECK(NitroPort_Gx3dScene()->count==2);
    NitroPort_Gx3dRasterize(pixels,NULL);
    CHECK((pixels[96*256+128]&0x7fff)==RGB(31,0,0));
    /* Direct-colour texture, nonzero texel with bit15 opaque. */
    reset_geometry();
    NitroPort_LcdcVram[0]=0xe0;NitroPort_LcdcVram[1]=0x83; /* blue + visible */
    NitroPort_GxDirectWrite(0x2a,(7u<<26));
    triangle(0,RGB(31,31,31));swap();
    NitroPort_Gx3dRasterize(pixels,NULL);
    CHECK((pixels[96*256+128]&0x7fff)==(0x83e0u&0x7fff));

    /* A 4x4-compressed 8x8 texture: all four-texel rows use colour #1.
     * Attribute descriptor in slot 1 picks direct palette mode 2. */
    reset_geometry();
    NitroPort_IoReg[0x241]=0x8b; /* bank B -> texture slot 1 */
    NitroPort_LcdcVram[0]=0x55;
    NitroPort_LcdcVram[1]=0x55;
    NitroPort_LcdcVram[2]=0x55;
    NitroPort_LcdcVram[3]=0x55;
    NitroPort_LcdcVram[0x20000]=0;
    NitroPort_LcdcVram[0x20001]=0x80; /* mode 2, base palette 0 */
    NitroPort_GxDirectWrite(0x2a,5u<<26);
    quad(0,RGB(31,31,31));
    swap();
    NitroPort_Gx3dRasterize(pixels,NULL);
    CHECK((pixels[96*256+128]&0x7fff)==RGB(31,0,0));
}
/* Vertices all out of the view, in display lists sent in pieces (as
 * NitroSystem's geometry buffer does) and a word at a time: no polygon of
 * theirs is drawn, and what they leave behind (the last coordinates, the
 * colour) holds for the vertices after them. (With the geometry thread,
 * such lists are passed over without working their vertices out.) */
static void test_hidden_vertices(void)
{
    const uint32_t part1[]={
        0x23232040u, 1, RGB(0,0,31),                 /* BEGIN quads, COLOR, VTX_16 x2 */
        word2(-9000,-3000), 777, word2(-6000,-3000), 777,
    };
    const uint32_t part2[]={
        0x25402323u,                                 /* VTX_16 x2, BEGIN triangles, VTX_XY */
        word2(-6000,3000), 777, word2(-9000,3000), 1234,
        0, word2(-3000,-3000),
    };
    const uint32_t part3[]={
        0x00412525u, word2(3000,-3000), word2(0,3000),   /* VTX_XY x2, END */
    };
    const NitroGx3dScene *scene;
    reset_geometry();
    NitroPort_GxDirectWrite(0x29,(3u<<6)|(31u<<16));     /* both sides */
    NitroPort_GxFifoWords(part1,sizeof(part1)/4);
    NitroPort_GxFifoWords(part2,sizeof(part2)/4);
    NitroPort_GxFifoWords(part3,sizeof(part3)/4);
    swap();
    scene=NitroPort_Gx3dScene();
    /* Only the triangle: blue (the hidden quad's colour), at the hidden
     * quad's last Z (its X/Y-only vertices keep it). */
    CHECK(scene->count==1);
    if(scene->count==1){
        CHECK(scene->triangles[0].v[0].color==RGB(0,0,31));
        CHECK(scene->triangles[0].v[0].clip[2]==1234);
        CHECK(scene->triangles[0].v[0].clip[0]==-3000);
    }
    /* A strip out to the right, its last vertex and END written a word at
     * a time; then one partly in view, which is drawn. */
    reset_geometry();
    NitroPort_GxDirectWrite(0x29,(3u<<6)|(31u<<16));
    {
        const uint32_t strip[]={
            0x23232040u, 2, RGB(31,0,0), word2(6000,-3000), 5, word2(6000,3000), 6,
            0x00000023u, word2(9000,0), 7,
        };
        const uint32_t partly[]={
            0x23232340u, 0, word2(2000,-3000), 8, word2(6000,-3000), 8, word2(6000,3000), 8,
        };
        NitroPort_GxFifoWords(strip,7);
        NitroPort_GxFifoWord(strip[7]);
        NitroPort_GxFifoWord(strip[8]);
        NitroPort_GxFifoWord(strip[9]);
        NitroPort_GxFifoWord(0x41u);                     /* END */
        NitroPort_GxFifoWord(0x20u);                     /* COLOR */
        NitroPort_GxFifoWord(RGB(0,31,0));
        NitroPort_GxFifoWords(partly,sizeof(partly)/4);
        NitroPort_GxFifoWord(0x41u);
    }
    swap();
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count>=1);
    if(scene->count>=1){
        CHECK(scene->triangles[0].v[0].color==RGB(0,31,0));
        CHECK(scene->triangles[0].v[0].clip[2]==8);
    }
}
/* Triangle strips: v0 v1 v2, then v2 v1 v3, v2 v3 v4 (GBATEK): each
 * triangle after the first uses the strip's last two vertices. */
static int strip_vertex_index(const NitroGx3dVertex *v, const int32_t *xs)
{
    int i;
    for(i=0;i<5;i++)if(v->x==xs[i])return i;
    return -1;
}
static void test_triangle_strip(void)
{
    static const int px[5]={-3000,-1500,0,1500,3000};
    static const int py[5]={-2000,2000,-2000,2000,-2000};
    int32_t xs[5];
    const NitroGx3dScene *scene;
    unsigned i;
    reset_geometry();
    NitroPort_GxDirectWrite(0x29,(3u<<6)|(31u<<16));    /* both sides */
    NitroPort_GxDirectWrite(0x40,2);                     /* triangle strip */
    for(i=0;i<5;i++)vertex(px[i],py[i],0);
    NitroPort_GxDirectWrite(0x41,0);
    swap();
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==3);
    /* Screen x of each strip vertex (1/256 pixels, as the scene has them). */
    for(i=0;i<5;i++)xs[i]=(int32_t)((((double)px[i]+4096)*256/(2*4096))*256+0.5);
    if(scene->count==3){
        static const int want[3][3]={{0,1,2},{2,1,3},{2,3,4}};
        for(i=0;i<3;i++){
            int k;
            for(k=0;k<3;k++)CHECK(strip_vertex_index(&scene->triangles[i].v[k],xs)==want[i][k]);
        }
    }
}

static void test_box_test(void)
{
    reset_geometry();
    /* Origin far outside the right clip plane, tiny 4.12 box. */
    NitroPort_GxDirectWrite(0x70,word2(5*ONE,0));
    NitroPort_GxDirectWrite(0x70,word2(0,ONE));
    NitroPort_GxDirectWrite(0x70,word2(ONE,ONE));
    NitroPort_Gx3dRefreshStatus();
    CHECK((read32(0x600)&2)==0);
    NitroPort_GxDirectWrite(0x70,word2(0,0));
    NitroPort_GxDirectWrite(0x70,word2(0,ONE));
    NitroPort_GxDirectWrite(0x70,word2(ONE,ONE));
    NitroPort_Gx3dRefreshStatus();
    CHECK((read32(0x600)&2)!=0);
}
/* With the sun shadows on, what isn't drawn but may cast a shadow into the
 * view is kept for them (shadow_triangles): a triangle facing away, one
 * outside the view's sides (within 4 w), one crossing them (whole); not a
 * translucent one, nor one too far out; box tests pass what's within 2 w. The scene after a SWAP_BUFFERS with them on. */
static void flat_triangle(int x0,int x1,int y0,int y1)
{
    NitroPort_GxDirectWrite(0x40,0);
    vertex(x0,y0,0);
    vertex(x1,y0,0);
    vertex((x0+x1)/2,y1,0);
    NitroPort_GxDirectWrite(0x41,0);
}
/* NitroPort_Gx3dTag: the game's mark on the polygons after it, in the
 * stream's order (0: none again): on each of their triangles, in batches
 * of their own, and on the in-between scene's. Nothing else changes. */
static void quad_at(int x,uint32_t attr);
static void swap_done(void);
static void tagged_quads(int dx)
{
    const uint32_t opaque=(3u<<6)|(31u<<16);
    quad_at(-4000+dx,opaque);
    NitroPort_Gx3dTag(0x1000u);
    quad_at(-1500+dx,opaque);
    NitroPort_Gx3dTag(0x1001u);
    quad_at(1000+dx,opaque);
    NitroPort_Gx3dTag(0);
    swap_done();
}
static void test_tags(void)
{
    static NitroGx3dGpuVertex verts[64];
    static const uint32_t want[6]={0,0,0x1000u,0x1000u,0x1001u,0x1001u};
    NitroGx3dBatch batches[8];
    const NitroGx3dScene *scene,*mid;
    size_t nb=0,n,i;
    unsigned dropped=0,matched=0,polygons=0;
    reset_geometry();
    NitroPort_SetGroundShadows(1);
    NitroPort_Gx3dSetInterpolation(1);
    swap_done();
    tagged_quads(0);
    scene=NitroPort_Gx3dScene();
    CHECK(scene && scene->count==6);
    if(scene && scene->count==6){
        for(i=0;i<6;i++)CHECK(scene->triangles[i].tag==want[i]);
        /* (the marked ones' whole triangles, apart) */
        CHECK(scene->tagged_count==4);
        for(i=0;i<4 && i<scene->tagged_count;i++)CHECK(scene->tagged_triangles[i].tag==want[2+i]);
        n=NitroPort_Gx3dBuildBatches(scene,verts,64,batches,8,&nb,&dropped);
        CHECK(n==18 && nb==3 && !dropped);
        if(nb==3){
            CHECK(batches[0].tag==0 && batches[0].first==0 && batches[0].count==6);
            CHECK(batches[1].tag==0x1000u && batches[1].first==6 && batches[1].count==6);
            CHECK(batches[2].tag==0x1001u && batches[2].first==12 && batches[2].count==6);
        }
    }
    /* the in-between scene's polygons: halfway, with their marks */
    tagged_quads(200);
    mid=NitroPort_Gx3dMidScene(&matched,&polygons);
    CHECK(mid && matched==3 && polygons==3 && mid->count==6);
    if(mid && mid->count==6){
        for(i=0;i<6;i++)CHECK(mid->triangles[i].tag==want[i]);
        CHECK(mid->triangles[2].v[0].clip[0]==-1400);
    }
    /* unmarked from here: one batch again */
    {
        const uint32_t opaque=(3u<<6)|(31u<<16);
        quad_at(-4000,opaque);
        quad_at(-1500,opaque);
        swap_done();
        scene=NitroPort_Gx3dScene();
        CHECK(scene && scene->count==4);
        if(scene && scene->count==4){
            for(i=0;i<4;i++)CHECK(scene->triangles[i].tag==0);
            NitroPort_Gx3dBuildBatches(scene,verts,64,batches,8,&nb,&dropped);
            CHECK(nb==1 && batches[0].tag==0);
        }
    }
    NitroPort_Gx3dSetInterpolation(0);
    NitroPort_SetGroundShadows(0);
}
/* NitroPort_Gx3dDim: the colours of the polygons after it darkened (a
 * character standing in a shadow), in the stream's order, the in-between
 * scene's too; nothing with the sun shadows off. White, times 64, 255 and
 * 128 255ths: red 8, green 31, blue 16 of 31. */
static void dimmed_quads(int dx)
{
    const uint32_t opaque=(3u<<6)|(31u<<16);
    quad_at(-4000+dx,opaque);
    NitroPort_Gx3dDim(0x80FF40u);
    quad_at(-1500+dx,opaque);
    NitroPort_Gx3dDim(0);
    quad_at(1000+dx,opaque);
    swap_done();
}
static void test_dim(void)
{
    static const uint16_t want[6]={0x7FFF,0x7FFF,(16u<<10)|(31u<<5)|8u,(16u<<10)|(31u<<5)|8u,0x7FFF,0x7FFF};
    const NitroGx3dScene *scene,*mid;
    unsigned matched=0,polygons=0;
    size_t i,k;
    reset_geometry();
    NitroPort_SetGroundShadows(1);
    NitroPort_Gx3dSetInterpolation(1);
    swap_done();
    dimmed_quads(0);
    scene=NitroPort_Gx3dScene();
    CHECK(scene && scene->count==6);
    if(scene && scene->count==6)
        for(i=0;i<6;i++)for(k=0;k<3;k++)CHECK((scene->triangles[i].v[k].color&0x7FFFu)==want[i]);
    dimmed_quads(200);
    mid=NitroPort_Gx3dMidScene(&matched,&polygons);
    CHECK(mid && mid->count==6);
    if(mid && mid->count==6)
        for(i=0;i<6;i++)for(k=0;k<3;k++)CHECK((mid->triangles[i].v[k].color&0x7FFFu)==want[i]);
    NitroPort_Gx3dSetInterpolation(0);
    NitroPort_SetGroundShadows(0);
    /* (off: as they are) */
    dimmed_quads(0);
    scene=NitroPort_Gx3dScene();
    CHECK(scene && scene->count==6);
    if(scene && scene->count==6)
        for(i=0;i<6;i++)for(k=0;k<3;k++)CHECK((scene->triangles[i].v[k].color&0x7FFFu)==0x7FFFu);
}
/* The marks only with the sun shadows on (NitroPort_SetGroundShadows): off,
 * nothing is marked or kept. With a mark set, the game's box tests pass
 * what's up to half a view beside the view (drawn there for its shadow);
 * not further, and not without a mark. */
static void box_at(int x)
{
    NitroPort_GxDirectWrite(0x70,word2((int16_t)x,0));
    NitroPort_GxDirectWrite(0x70,word2(0,ONE/4));
    NitroPort_GxDirectWrite(0x70,word2(ONE/4,ONE/4));
    NitroPort_Gx3dRefreshStatus();
}
static void test_tag_rules(void)
{
    const uint32_t opaque=(3u<<6)|(31u<<16);
    const NitroGx3dScene *scene;
    reset_geometry();
    NitroPort_Gx3dTag(0x3000u);
    box_at(ONE+ONE/2);
    CHECK((read32(0x600)&2)==0);
    quad_at(-1000,opaque);
    NitroPort_Gx3dTag(0);
    swap_done();
    scene=NitroPort_Gx3dScene();
    CHECK(scene && scene->count==2 && scene->tagged_count==0);
    if(scene && scene->count==2)CHECK(scene->triangles[0].tag==0 && scene->triangles[1].tag==0);
    NitroPort_SetGroundShadows(1);
    box_at(ONE+ONE/2);
    CHECK((read32(0x600)&2)==0);                 /* (no mark: as ever) */
    NitroPort_Gx3dTag(NITRO_GX3D_TAG_PROP|2u);
    box_at(ONE+ONE/2);
    CHECK((read32(0x600)&2)!=0);                 /* (beside the view, in reach) */
    box_at(3*ONE);
    CHECK((read32(0x600)&2)==0);                 /* (too far) */
    box_at(0);
    CHECK((read32(0x600)&2)!=0);
    quad_at(-1000,opaque);
    NitroPort_Gx3dTag(0);
    box_at(ONE+ONE/2);
    CHECK((read32(0x600)&2)==0);
    swap_done();
    scene=NitroPort_Gx3dScene();
    CHECK(scene && scene->count==2 && scene->tagged_count==2);
    if(scene && scene->count==2)CHECK(scene->triangles[0].tag==(NITRO_GX3D_TAG_PROP|2u));
    CHECK(NITRO_GX3D_TAG_IS_PROP(NITRO_GX3D_TAG_PROP|2u) && !NITRO_GX3D_TAG_IS_ROUND(NITRO_GX3D_TAG_PROP|2u));
    CHECK(NITRO_GX3D_TAG_IS_ROUND(0x1001u) && !NITRO_GX3D_TAG_IS_PROP(0x1001u) && !NITRO_GX3D_TAG_IS_PROP(0x1000u));
    NitroPort_SetGroundShadows(0);
}
/* The marked polygons' triangles kept whole (NitroGx3dScene.
 * tagged_triangles): one across the view's side not clipped there, one
 * past it kept too (within reach: 4 w), unmarked ones and one out of
 * reach not; the scene's own triangles as ever (clipped, or none). As
 * vertices (NitroPort_Gx3dBuildTaggedBatches): a batch a mark. The
 * in-between scene's: halfway. */
static void whole_quads(int dx)
{
    const uint32_t opaque=(3u<<6)|(31u<<16);
    quad_at(-1000+dx,opaque);            /* (unmarked, in the view) */
    NitroPort_Gx3dTag(0x3000u);
    quad_at(3000+dx,opaque);             /* (across the right side: the view ends at 4096) */
    NitroPort_Gx3dTag(0x3001u);
    quad_at(5000+dx,opaque);             /* (past it) */
    NitroPort_Gx3dTag(0x3002u);
    quad_at(20000,opaque);               /* (out of reach) */
    NitroPort_Gx3dTag(0);
    quad_at(6000,opaque);                /* (unmarked, past it) */
    swap_done();
}
static void test_tagged_whole(void)
{
    static NitroGx3dGpuVertex verts[64];
    NitroGx3dBatch batches[8];
    const NitroGx3dScene *scene,*mid;
    size_t nb=0,n,i;
    int32_t x0=0,x1=0;
    unsigned k;
    reset_geometry();
    NitroPort_SetGroundShadows(1);
    NitroPort_Gx3dSetInterpolation(1);
    swap_done();
    whole_quads(0);
    scene=NitroPort_Gx3dScene();
    CHECK(scene && scene->tagged_count==4);
    if(scene && scene->tagged_count==4){
        const NitroGx3dTriangle *t=scene->tagged_triangles;
        unsigned marked=0;
        CHECK(t[0].tag==0x3000u && t[1].tag==0x3000u && t[2].tag==0x3001u && t[3].tag==0x3001u);
        /* whole: the game's own corners, past the view's side */
        CHECK(t[0].v[0].clip[0]==3000 && t[0].v[1].clip[0]==5000 && t[0].v[2].clip[0]==5000);
        CHECK(t[1].v[0].clip[0]==3000 && t[1].v[1].clip[0]==5000 && t[1].v[2].clip[0]==3000);
        CHECK(t[2].v[0].clip[0]==5000 && t[2].v[1].clip[0]==7000);
        CHECK(t[0].v[1].x>256*256 && t[0].v[0].x<256*256);   /* (off the screen's right; on it) */
        x0=t[0].v[0].x;
        /* the scene's own: the first clipped at the side, the second not
         * there at all, the unmarked one as ever */
        for(i=0;i<scene->count;i++){
            const NitroGx3dTriangle *tri=&scene->triangles[i];
            CHECK(tri->tag==0 || tri->tag==0x3000u);
            if(tri->tag){
                marked++;
                for(k=0;k<3;k++)CHECK(tri->v[k].clip[0]<=4100);
            }
        }
        CHECK(marked>=2);
        n=NitroPort_Gx3dBuildTaggedBatches(scene,100,verts,64,batches,8,&nb);
        CHECK(n==12 && nb==2);
        if(nb==2){
            CHECK(batches[0].tag==0x3000u && batches[0].first==100 && batches[0].count==6 && !batches[0].translucent);
            CHECK(batches[1].tag==0x3001u && batches[1].first==106 && batches[1].count==6);
            CHECK(verts[1].position[0]>verts[1].position[3]);   /* (x past w: beside the view) */
            CHECK(verts[0].position[0]<verts[0].position[3] && verts[0].position[3]>0.0f);
        }
        /* (no room: what fits) */
        CHECK(NitroPort_Gx3dBuildTaggedBatches(scene,0,verts,5,batches,8,&nb)==3 && nb==1);
    }
    whole_quads(200);
    scene=NitroPort_Gx3dScene();
    CHECK(scene && scene->tagged_count==4);
    if(scene && scene->tagged_count==4)x1=scene->tagged_triangles[0].v[0].x;
    mid=NitroPort_Gx3dMidScene(NULL,NULL);
    CHECK(mid && mid->tagged_count==4);
    if(mid && mid->tagged_count==4){
        int32_t xm=mid->tagged_triangles[0].v[0].x;
        CHECK(x1>x0 && xm*2>=x0+x1-2 && xm*2<=x0+x1+2);
        CHECK(mid->tagged_triangles[0].tag==0x3000u && mid->tagged_triangles[3].tag==0x3001u);
        CHECK(mid->tagged_triangles[0].v[0].clip[3]==scene->tagged_triangles[0].v[0].clip[3]);
    }
    /* unmarked scenes: none */
    {
        const uint32_t opaque=(3u<<6)|(31u<<16);
        quad_at(-1000,opaque);
        quad_at(5000,opaque);
        swap_done();
        scene=NitroPort_Gx3dScene();
        CHECK(scene && scene->tagged_count==0);
    }
    NitroPort_Gx3dSetInterpolation(0);
    NitroPort_SetGroundShadows(0);
}
/* A quad 2000 wide, its left side at x (attr: POLYGON_ATTR). */
static void quad_at(int x,uint32_t attr)
{
    NitroPort_GxDirectWrite(0x29,attr);
    NitroPort_GxDirectWrite(0x20,0x7fff);
    NitroPort_GxDirectWrite(0x40,1);
    vertex(x,-1000,0);
    vertex(x+2000,-1000,0);
    vertex(x+2000,1000,0);
    vertex(x,1000,0);
    NitroPort_GxDirectWrite(0x41,0);
}
/* A scene's end, and (with the geometry thread) the thread caught up: it
 * leaves out scenes it's two behind on, and their polygons with them. */
static void swap_done(void){swap();NitroPort_Gx3dScene();}
/* The in-between scenes (NitroPort_Gx3dSetInterpolation): a polygon
 * halfway between its places in the scenes either side; one with no
 * match, or one that jumped, where the newer scene has it; none after a
 * cut, nor with them off. */
static void test_interpolation(void)
{
    const NitroGx3dScene *mid;
    unsigned matched=99,polygons=99;
    int i;
    const uint32_t opaque=(3u<<6)|(31u<<16);
    reset_geometry();
    NitroPort_Gx3dSetInterpolation(1);
    swap_done();                             /* (on from here) */
    quad_at(-3000,opaque);
    swap_done();
    CHECK(NitroPort_Gx3dInterpolation());
    CHECK(NitroPort_Gx3dMidScene(NULL,NULL)==NULL);   /* (nothing before it) */
    quad_at(-2800,opaque);
    swap_done();
    mid=NitroPort_Gx3dMidScene(&matched,&polygons);
    CHECK(mid!=NULL);
    CHECK(matched==1 && polygons==1);
    /* (which of the game's SWAP_BUFFERS: its scene's, and the one before's
     * for the scrolls halfway) */
    CHECK(mid && mid->swap_seq==NitroPort_Gx3dSwapsMade() && mid->swap_seq_before+1u==mid->swap_seq);
    CHECK(mid && mid->count==2);
    if(mid && mid->count==2){
        CHECK(mid->triangles[0].v[0].clip[0]==-2900);   /* halfway: (-3000 + -2800) / 2 */
        CHECK(mid->triangles[0].v[1].clip[0]==-900);
        CHECK(mid->triangles[0].v[0].clip[3]==ONE);
    }
    /* a new one (no match: where it is), and the quad on */
    quad_at(-2600,opaque);
    triangle(0,0x001f);
    swap_done();
    mid=NitroPort_Gx3dMidScene(&matched,&polygons);
    CHECK(mid && matched==1 && polygons==2);
    if(mid && mid->count==3){
        CHECK(mid->triangles[0].v[0].clip[0]==-2700);
        CHECK(mid->triangles[2].v[0].clip[0]==-3000);  /* the triangle as drawn */
    }else CHECK(0);
    {
        /* the display's way: the acquired scene's own in-between scene,
         * kept with it while it's held (scenes made meanwhile have theirs) */
        uint32_t serial=0;
        const NitroGx3dScene *scene=NitroPort_Gx3dAcquireScene(&serial);
        const NitroGx3dScene *held=scene?NitroPort_Gx3dMidOf(scene):NULL;
        CHECK(scene!=NULL && held==mid);
        CHECK(NitroPort_Gx3dMidOf(NULL)==NULL);
        quad_at(-2400,opaque);
        swap_done();
        CHECK(held && held->count==3 && held->triangles[0].v[0].clip[0]==-2700);
        CHECK(NitroPort_Gx3dMidScene(NULL,NULL)!=held);
        if(scene)NitroPort_Gx3dReleaseScene(scene);
        quad_at(-2600,opaque);
        triangle(0,0x001f);
        swap_done();
    }
    /* a new one while the scene moves (8 quads 200 to the right: 6.25 DS
     * pixels): where the scene's motion puts it halfway, 100 back (a
     * model coming into the view, not half a step ahead of the rest) */
    for(i=0;i<8;i++)quad_at(-4000+500*i,opaque);
    swap_done();
    for(i=0;i<8;i++)quad_at(-3800+500*i,opaque);
    triangle(0,0x001f);
    swap_done();
    mid=NitroPort_Gx3dMidScene(&matched,&polygons);
    CHECK(mid && matched==8 && polygons==9);
    if(mid && mid->count==17){
        CHECK(mid->triangles[0].v[0].clip[0]==-3900);   /* (a quad: halfway) */
        CHECK(mid->triangles[16].v[0].clip[0]==-3100);  /* the triangle */
        CHECK(mid->triangles[16].v[0].clip[1]==-3000);
    }else CHECK(0);
    /* and one the scene's motion takes out of the view: halfway out (on
     * the right edge, 100 further right, cut at x = w), not gone early */
    for(i=0;i<8;i++)quad_at(-4000+500*i,opaque);
    NitroPort_GxDirectWrite(0x20,0x03e0);
    NitroPort_GxDirectWrite(0x40,0);
    vertex(3900,-100,0);vertex(4090,-100,0);vertex(4000,100,0);
    NitroPort_GxDirectWrite(0x41,0);
    swap_done();
    for(i=0;i<8;i++)quad_at(-3800+500*i,opaque);
    swap_done();
    mid=NitroPort_Gx3dMidScene(&matched,&polygons);
    CHECK(mid && matched==8 && polygons==8);
    if(mid && mid->count>16){
        const NitroGx3dTriangle *t=&mid->triangles[16];
        int k,lo=99999,hi=-99999;
        for(k=0;k<3;k++){
            if(t->v[k].clip[0]<lo)lo=t->v[k].clip[0];
            if(t->v[k].clip[0]>hi)hi=t->v[k].clip[0];
        }
        CHECK(t->v[0].color==0x03e0);
        CHECK(lo==4000 && hi==4096);
    }else CHECK(0);
    quad_at(-2600,opaque);
    triangle(0,0x001f);
    swap_done();
    /* a jump (112 DS pixels in a scene): where it is now */
    quad_at(1000,opaque);
    swap_done();
    mid=NitroPort_Gx3dMidScene(&matched,&polygons);
    CHECK(mid && matched==0 && polygons==1);
    CHECK(mid && mid->count==2 && mid->triangles[0].v[0].clip[0]==1000);
    /* a cut: 20 polygons, none of the kind before */
    for(i=0;i<20;i++)triangle(0,0x7fff);
    swap_done();
    for(i=0;i<20;i++)quad_at(-3000,opaque|(1u<<24));   /* (polygon ID 1: another kind) */
    swap_done();
    CHECK(NitroPort_Gx3dMidScene(&matched,&polygons)==NULL);
    CHECK(matched==0 && polygons==20);
    /* off */
    NitroPort_Gx3dSetInterpolation(0);
    quad_at(-3000,opaque);
    swap_done();
    quad_at(-2800,opaque);
    swap_done();
    CHECK(!NitroPort_Gx3dInterpolation());
    CHECK(NitroPort_Gx3dMidScene(NULL,NULL)==NULL);
}
/* A polygon wholly inside the view in both scenes: its in-between made
 * from the two scenes' screen positions (not clipped, nor projected
 * again), and still where the halfway point projects to, to 1/256 pixel:
 * weighed by w, not halfway on the screen (here w changes by an eighth). */
static void deep_quad_at(int x,int z)
{
    NitroPort_GxDirectWrite(0x29,(3u<<6)|(31u<<16));
    NitroPort_GxDirectWrite(0x20,0x7fff);
    NitroPort_GxDirectWrite(0x40,1);
    vertex(x,-1000,z);
    vertex(x+2000,-1000,z);
    vertex(x+2000,1000,z);
    vertex(x,1000,z);
    NitroPort_GxDirectWrite(0x41,0);
}
static void test_interpolation_blended(void)
{
    static const uint32_t proj[16]={ONE,0,0,0, 0,ONE,0,0, 0,0,ONE,ONE, 0,0,0,2*ONE};
    const NitroGx3dScene *mid;
    unsigned k,matched=0,polygons=0;
    reset_geometry();
    NitroPort_GxDirectWrite(0x10,0);
    for(k=0;k<16;k++)NitroPort_GxDirectWrite(0x16,proj[k]);
    NitroPort_GxDirectWrite(0x10,2);
    NitroPort_Gx3dSetInterpolation(1);
    swap_done();
    deep_quad_at(-3000,0);                 /* (w 2) */
    swap_done();
    deep_quad_at(-2400,-1024);             /* (w 1.75, and 600 to the right) */
    swap_done();
    mid=NitroPort_Gx3dMidScene(&matched,&polygons);
    CHECK(mid && matched==1 && polygons==1 && mid->count==2);
    if(mid && mid->count==2){
        int worst=0,off=0;
        unsigned t;
        for(t=0;t<2;t++)for(k=0;k<3;k++){
            const NitroGx3dVertex *v=&mid->triangles[t].v[k];
            double w=v->clip[3];
            int x=(int)floor((v->clip[0]+w)*256.0/(2*w)*256+0.5);
            int y=(int)floor((w-v->clip[1])*192.0/(2*w)*256+0.5);
            int dx=abs(v->x-x),dy=abs(v->y-y);
            if(dx>worst)worst=dx;
            if(dy>worst)worst=dy;
            if(fabs(v->inv_w*w-1.0)>1e-5)off=1;
        }
        CHECK(mid->triangles[0].v[0].clip[3]==(8192+7168)/2);
        CHECK(worst<=1);
        CHECK(!off);
    }
    NitroPort_Gx3dSetInterpolation(0);
    reset_geometry();
}
/* The camera's move, in clip space (the field's camera keeps its angle):
 * a column of rows of one kind, touching, the camera coming nearer (w
 * from 2 to 1.8), so each row moves on the screen by its own amount, the
 * outer ones further than the gap between rows (a ledge's steps near the
 * screen's bottom riding the Cycling Road, white lines between them in the
 * in-between frames, 2026-11-02). Each row halfway to its own place, and
 * a new row at the column's end (none before) halfway as the camera
 * moved, not as the screen's motion: no gap. */
static void row_at(int y,int z)
{
    NitroPort_GxDirectWrite(0x29,(3u<<6)|(31u<<16));
    NitroPort_GxDirectWrite(0x20,0x7fff);
    NitroPort_GxDirectWrite(0x40,1);
    vertex(-200,y,z);
    vertex(200,y,z);
    vertex(200,y+400,z);
    vertex(-200,y+400,z);
    NitroPort_GxDirectWrite(0x41,0);
}
static void test_interpolation_camera_move(void)
{
    static const uint32_t proj[16]={ONE,0,0,0, 0,ONE,0,0, 0,0,ONE,ONE, 0,0,0,2*ONE};
    const NitroGx3dScene *mid;
    unsigned k,matched=0,polygons=0;
    int r,scene,bad=0,badNew=0;
    reset_geometry();
    NitroPort_GxDirectWrite(0x10,0);
    for(k=0;k<16;k++)NitroPort_GxDirectWrite(0x16,proj[k]);
    NitroPort_GxDirectWrite(0x10,2);
    NitroPort_Gx3dSetInterpolation(1);
    swap_done();
    for(scene=0;scene<2;scene++){
        int z=scene?-820:0;   /* (w 2, then 1.8) */
        for(r=-12;r<12;r++)row_at(400*r,z);
        if(scene)row_at(400*12,z);   /* (new, at the end) */
        swap_done();
    }
    mid=NitroPort_Gx3dMidScene(&matched,&polygons);
    CHECK(mid && polygons==25 && matched>=24);
    if(mid && mid->count==50){
        for(r=0;r<25;r++){
            const NitroGx3dVertex *v=&mid->triangles[2*r].v[0];
            if(r<24 && (v->clip[1]!=400*(r-12) || v->clip[3]!=(8192+(8192-820))/2))bad++;
            if(r==24 && (abs(v->clip[1]-400*12)>2 || abs(v->clip[3]-(8192+(8192-820))/2)>2))badNew++;
        }
        CHECK(bad==0);
        CHECK(badNew==0);
    }else CHECK(0);
    NitroPort_Gx3dSetInterpolation(0);
    reset_geometry();
}
/* (a small quad, its corner at x, y) */
static void small_quad_at(int x,int y,uint32_t attr)
{
    NitroPort_GxDirectWrite(0x29,attr);
    NitroPort_GxDirectWrite(0x20,0x7fff);
    NitroPort_GxDirectWrite(0x40,1);
    vertex(x,y,0);
    vertex(x+400,y,0);
    vertex(x+400,y+400,0);
    vertex(x,y+400,0);
    NitroPort_GxDirectWrite(0x41,0);
}
/* What the camera follows (the player, and one who follows him: Cheryl in
 * Eterna Forest) stays where it was on the screen as the scene moves. The
 * scene moving further than half the gap between the two (at a run, a
 * scene left out): the follower in its own place halfway, not halfway
 * from where the player was (she jumped about). */
static void test_interpolation_followed(void)
{
    const NitroGx3dScene *mid;
    unsigned matched=0,polygons=0;
    int i,scene;
    const uint32_t opaque=(3u<<6)|(31u<<16);
    reset_geometry();
    NitroPort_Gx3dSetInterpolation(1);
    swap_done();
    /* the map: 8 of them, 256 (8 DS pixels) to the left each scene; the
     * follower 448 (14 DS pixels) left of the player, both still */
    for(scene=0;scene<2;scene++){
        for(i=0;i<8;i++)small_quad_at(-3600+900*i-256*scene,-3000,opaque);
        small_quad_at(-448,0,opaque);
        small_quad_at(0,0,opaque);
        swap_done();
    }
    mid=NitroPort_Gx3dMidScene(&matched,&polygons);
    CHECK(mid && matched==10 && polygons==10);
    if(mid && mid->count==20){
        CHECK(mid->triangles[0].v[0].clip[0]==-3600-128);   /* the map: halfway */
        CHECK(mid->triangles[16].v[0].clip[0]==-448);       /* the follower: where she is */
        CHECK(mid->triangles[18].v[0].clip[0]==0);          /* the player */
    }else CHECK(0);
    /* and one who walks on her own, past the player: still halfway */
    for(scene=0;scene<2;scene++){
        for(i=0;i<8;i++)small_quad_at(-3600+900*i,-3000,opaque);
        small_quad_at(-448+64*scene,0,opaque);
        small_quad_at(0,0,opaque);
        swap_done();
    }
    mid=NitroPort_Gx3dMidScene(&matched,&polygons);
    CHECK(mid && mid->count==20 && mid->triangles[16].v[0].clip[0]==-448+32);
    NitroPort_Gx3dSetInterpolation(0);
}
/* A figure new in the scene beside another of its kind already there,
 * both still (the follower's Poké Ball made again beside the player,
 * 2026-10-29): the player is paired with himself; the new one with
 * nothing, where it is, not halfway from the player. */
static void test_interpolation_one_each(void)
{
    const NitroGx3dScene *mid;
    unsigned matched=0,polygons=0;
    int i,scene;
    const uint32_t opaque=(3u<<6)|(31u<<16);
    reset_geometry();
    NitroPort_Gx3dSetInterpolation(1);
    swap_done();
    for(scene=0;scene<2;scene++){
        for(i=0;i<8;i++)small_quad_at(-3600+900*i,-3000,opaque);
        if(scene==1)small_quad_at(-448,0,opaque);   /* (the new one, before the player) */
        small_quad_at(0,0,opaque);
        swap_done();
    }
    mid=NitroPort_Gx3dMidScene(&matched,&polygons);
    CHECK(mid && polygons==10 && matched==9);
    if(mid && mid->count==20){
        CHECK(mid->triangles[16].v[0].clip[0]==-448);   /* the new one: where it is */
        CHECK(mid->triangles[18].v[0].clip[0]==0);      /* the player */
    }else CHECK(0);
    NitroPort_Gx3dSetInterpolation(0);
}
/* A map's block coming into the view: a new tile at the list's start,
 * all the rest one place on in the order, so the order pairs each tile
 * with its neighbour (Route 205's lawn at a run: stretched stairs and
 * holes in the in-between scene). The scene's motion the most of them fit
 * (the scene before's here): each tile halfway along it. */
static void test_interpolation_order_shift(void)
{
    const NitroGx3dScene *mid;
    unsigned matched=0,polygons=0;
    int i,scene;
    const uint32_t opaque=(3u<<6)|(31u<<16);
    reset_geometry();
    NitroPort_Gx3dSetInterpolation(1);
    swap_done();
    uint64_t part[4];
    uint32_t searched0=0,searched=0;
    /* 16 tiles, 256 (8 DS pixels) to the left each scene */
    for(scene=0;scene<3;scene++){
        if(scene==2){
            small_quad_at(3200-256*scene,1000,opaque);   /* (the new one, first) */
            NitroPort_Gx3dMatchWork(part,NULL,&searched0,NULL);
        }
        for(i=0;i<16;i++)small_quad_at(-3600+450*i+70*(i%3)-256*scene,-3000,opaque);
        swap_done();
    }
    mid=NitroPort_Gx3dMidScene(&matched,&polygons);
    CHECK(mid && polygons==17 && matched>=16);
    /* (one off the order after the new one: looked for in the window, the
     * new one and the first after it alone, the rest at that shift) */
    NitroPort_Gx3dMatchWork(part,NULL,&searched,NULL);
    CHECK(searched-searched0<=2u);
    if(mid && mid->count>=34){
        int ok=1;
        for(i=0;i<16;i++){
            /* (after the new one's two triangles) */
            if(mid->triangles[2+2*i].v[0].clip[0]!=-3600+450*i+70*(i%3)-256-128)ok=0;
        }
        CHECK(ok);
    }else CHECK(0);
    NitroPort_Gx3dSetInterpolation(0);
}
/* A forest: trees of one kind (four quads each) in a grid, row by row,
 * those beside the view not sent, as the trees' parts are; the camera
 * going down, then turning right, a column coming into the view. The
 * order's pairs after the first new tree are trees with their
 * neighbours, and the scene before's motion is down: neither fits. Still
 * each tree halfway between where it was and where it is, as the view
 * halfway sees it (log 855d604a, "the trees merging or overlapping when
 * moving around": walked through on a PC, a forest's trees halfway to
 * their neighbours' places). */
static void forest_quad(int x,int y,int w)
{
    NitroPort_GxDirectWrite(0x29,(3u<<6)|(31u<<16));
    NitroPort_GxDirectWrite(0x20,0x7fff);
    NitroPort_GxDirectWrite(0x40,1);
    vertex(x,y,0);
    vertex(x+w,y,0);
    vertex(x+w,y+w,0);
    vertex(x,y+w,0);
    NitroPort_GxDirectWrite(0x41,0);
}
static void forest_at(int camx,int camy)
{
    int r,i,a,b;
    for(r=-6;r<=6;r++){
        for(i=-12;i<=12;i++){
            int x=i*1000-camx,y=r*1000-camy;
            if(x<-5096 || x>4096 || y<-5096 || y>4096)continue;
            for(a=0;a<2;a++)for(b=0;b<2;b++)forest_quad(x+a*333,y+b*333,313);
        }
    }
}
static void test_interpolation_grid_turn(void)
{
    static NitroGx3dVertex want[1400];
    const NitroGx3dScene *mid;
    unsigned matched=0,polygons=0,nwant=0,i,k;
    static const int camx[4]={700,700,700,800},camy[4]={0,30,60,60};
    int scene,bad=0,inside=0;
    /* the view halfway, as it is */
    reset_geometry();
    swap_done();
    forest_at(750,60);
    swap();
    mid=NitroPort_Gx3dScene();
    for(i=0;mid && i<mid->count && nwant<1400u;i++)want[nwant++]=mid->triangles[i].v[0];
    reset_geometry();
    NitroPort_Gx3dSetInterpolation(1);
    swap_done();
    for(scene=0;scene<4;scene++){
        forest_at(camx[scene],camy[scene]);
        swap_done();
    }
    mid=NitroPort_Gx3dMidScene(&matched,&polygons);
    CHECK(mid && mid->count>100);
    for(i=0;mid && i<mid->count;i++){
        const NitroGx3dVertex *v=&mid->triangles[i].v[0];
        int near=0;
        /* (away from the view's sides, where the new ones are: where they are) */
        if(v->clip[0]<-3000 || v->clip[0]>3000 || v->clip[1]<-3000 || v->clip[1]>3000)continue;
        inside++;
        for(k=0;k<nwant && !near;k++)near=abs(want[k].clip[0]-v->clip[0])<=8 && abs(want[k].clip[1]-v->clip[1])<=8;
        if(!near)bad++;
    }
    CHECK(inside>100 && bad==0);
    if(bad)printf("  forest turning: %d of %d triangles not halfway\n",bad,inside);
    NitroPort_Gx3dSetInterpolation(0);
}
/* A floor moving a tile a scene (the bike's top gear): each tile where
 * its neighbour was, rows of them further apart nearer the camera (the
 * perspective). Still a camera moving: each tile halfway along its own
 * row's motion, not where it is now. */
static void test_interpolation_tile_a_scene(void)
{
    const NitroGx3dScene *mid;
    unsigned matched=0,polygons=0;
    int i,r,scene,bad=0,t=0;
    const uint32_t opaque=(3u<<6)|(31u<<16);
    reset_geometry();
    NitroPort_Gx3dSetInterpolation(1);
    swap_done();
    for(scene=0;scene<3;scene++){
        for(r=0;r<4;r++){
            int sp=256+64*r;
            for(i=0;i<16;i++)small_quad_at(-3000+sp*(i-scene),-3000+1500*r,opaque);
        }
        swap_done();
    }
    mid=NitroPort_Gx3dMidScene(&matched,&polygons);
    CHECK(mid && polygons==64);
    if(mid && mid->count==128){
        for(r=0;r<4;r++){
            int sp=256+64*r;
            for(i=0;i<16;i++,t++){
                int want=-3000+sp*(i-2)+sp/2,got=mid->triangles[2*t].v[0].clip[0];
                if(got<want-8 || got>want+8)bad++;
            }
        }
        CHECK(bad==0);
    }else CHECK(0);
    NitroPort_Gx3dSetInterpolation(0);
}
/* A model that sways where it is (the starters' Poké Balls in their
 * briefcase): its parts a few pixels from where they were, some nearer a
 * neighbour of their kind than their own place. The scene still: each
 * part with the one the order gives (bits of the wrong ones made grey
 * blocks). */
static void test_interpolation_swaying(void)
{
    const NitroGx3dScene *mid;
    unsigned matched=0,polygons=0;
    int i,scene;
    const uint32_t opaque=(3u<<6)|(31u<<16);
    reset_geometry();
    NitroPort_Gx3dSetInterpolation(1);
    swap_done();
    for(scene=0;scene<2;scene++){
        /* the still room around it: another kind */
        for(i=0;i<12;i++)small_quad_at(-3600+600*i,-3000,opaque|(1u<<24));
        /* the model: 6 parts 120 apart, every other one 100 right, the
         * rest 100 left */
        for(i=0;i<6;i++)small_quad_at(-600+120*i+(scene?(i&1?-100:100):0),0,opaque);
        swap_done();
    }
    mid=NitroPort_Gx3dMidScene(&matched,&polygons);
    CHECK(mid && polygons==18 && matched==18);
    if(mid && mid->count==36){
        int ok=1;
        for(i=0;i<6;i++){
            if(mid->triangles[24+2*i].v[0].clip[0]!=-600+120*i+(i&1?-50:50))ok=0;
        }
        CHECK(ok);
    }else CHECK(0);
    NitroPort_Gx3dSetInterpolation(0);
}
/* (a small quad of a model's, its corner at x, y, its part of the
 * texture its own: texture coordinates from part) */
static void part_quad_at(int x,int y,int part,uint32_t attr)
{
    static const int corner[4][2]={{0,0},{8,0},{8,8},{0,8}};
    int k;
    NitroPort_GxDirectWrite(0x29,attr);
    NitroPort_GxDirectWrite(0x20,0x7fff);
    NitroPort_GxDirectWrite(0x40,1);
    for(k=0;k<4;k++){
        NitroPort_GxDirectWrite(0x22,word2((int16_t)((part*8+corner[k][0])*16),(int16_t)(corner[k][1]*16)));
        vertex(x+(k==1||k==2?400:0),y+(k>=2?400:0),0);
    }
    NitroPort_GxDirectWrite(0x41,0);
}
/* A model moving fast, its parts of one kind each nearer another part's
 * place in the scene before than its own (the starters' Poké Balls
 * jumping out of the briefcase, spinning, 2026-11-06: their faces paired
 * with each other's, grey specks in the in-between scenes): each part is
 * paired with itself, the order's pair, the same part of the texture
 * (same_st), and is halfway along its own move. */
static void test_interpolation_fast_model(void)
{
    const NitroGx3dScene *mid;
    unsigned matched=0,polygons=0;
    int i,scene;
    const uint32_t opaque=(3u<<6)|(31u<<16);
    reset_geometry();
    NitroPort_Gx3dSetInterpolation(1);
    swap_done();
    for(scene=0;scene<2;scene++){
        /* the still room around it: another kind */
        for(i=0;i<12;i++)small_quad_at(-3600+600*i,-3000,opaque|(1u<<24));
        /* the model: 4 parts 300 apart (9 DS pixels), all 270 right: each
         * 30 from where the next one was */
        for(i=0;i<4;i++)part_quad_at(-600+300*i+(scene?270:0),0,i,opaque);
        swap_done();
    }
    mid=NitroPort_Gx3dMidScene(&matched,&polygons);
    CHECK(mid && polygons==16 && matched==16);
    if(mid && mid->count==32){
        int ok=1;
        for(i=0;i<4;i++){
            if(mid->triangles[24+2*i].v[0].clip[0]!=-600+300*i+135)ok=0;
        }
        CHECK(ok);
    }else CHECK(0);
    NitroPort_Gx3dSetInterpolation(0);
}
/* PIXEL PERFECT's sprites (the 400 x 240 view): a textured quad, every
 * corner at one depth, moving by a fraction of a pixel a frame across is
 * soft that way (NitroGx3dTriangle.soft), in its scene and its in-between
 * scene; by a whole number of pixels a frame, or untextured, it isn't. */
static void textured_quad_at(int x)
{
    NitroPort_GxDirectWrite(0x2a,(3u<<26)|(2u<<20)|(2u<<23));   /* 16 colours, 32 x 32 */
    quad_at(x,(3u<<6)|(31u<<16));
    NitroPort_GxDirectWrite(0x2a,0);
}
static void test_soft_sprites(void)
{
    const NitroGx3dScene *scene,*mid;
    int i;
    reset_geometry();
    NitroPort_Gx3dSetView(400,240);
    NitroPort_Gx3dSetInterpolation(1);
    swap_done();
    textured_quad_at(-3000);
    swap_done();
    /* 89 units a scene: about 2.2 pixels a frame across */
    textured_quad_at(-3000+89);
    quad_at(-3000+89,(3u<<6)|(31u<<16));                        /* (untextured) */
    swap_done();
    scene=NitroPort_Gx3dScene();
    mid=NitroPort_Gx3dMidScene(NULL,NULL);
    CHECK(scene && scene->count==4 && mid && mid->count==4);
    if(scene && scene->count==4 && mid && mid->count==4){
        for(i=0;i<2;i++)CHECK(scene->triangles[i].soft==NITRO_GX3D_SOFT_X && mid->triangles[i].soft==NITRO_GX3D_SOFT_X);
        for(i=2;i<4;i++)CHECK(scene->triangles[i].soft==0 && mid->triangles[i].soft==0);
    }
    /* still: not */
    textured_quad_at(-3000+89);
    quad_at(-3000+89,(3u<<6)|(31u<<16));
    swap_done();
    scene=NitroPort_Gx3dScene();
    CHECK(scene && scene->count==4 && scene->triangles[0].soft==0 && scene->triangles[1].soft==0);
    NitroPort_Gx3dSetInterpolation(0);
    NitroPort_Gx3dSetView(256,192);
    swap_done();
}
/* PIXEL PERFECT's sprites a texel a pixel (port_gx3d_vertex.c,
 * sprite_texel_a_pixel): a person's quad (32 x 32 texels) drawn by the
 * camera at 35.7 pixels and a fraction of a pixel off comes out 32 pixels
 * on pixel corners, its feet where they were; one scaled on purpose, one
 * not facing the camera, one of a room's own in an orthographic camera's
 * scene, or the 1.25x field, as it was. */
static NitroGx3dScene sSpriteScene;
static void sprite_quad(NitroGx3dScene *sc,float px0,float py0,float size,int32_t w2)
{
    /* (corners in screen pixels of a 400 x 240 view; s, t in texels) */
    static const float cs[4]={0,32,32,0}, ct[4]={32,32,0,0};
    static const int tri[2][3]={{0,1,2},{0,2,3}};
    int i,k;
    sc->count=2;
    for(i=0;i<2;i++){
        NitroGx3dTriangle *t=&sc->triangles[i];
        memset(t,0,sizeof(*t));
        t->polygon_attr=(31u<<16);
        t->texture_param=(3u<<26)|(2u<<20)|(2u<<23);   /* 16 colours, 32 x 32 */
        for(k=0;k<3;k++){
            int c=tri[i][k];
            NitroGx3dVertex *v=&t->v[k];
            float x=px0+cs[c]/32.0f*size, y=py0+ct[c]/32.0f*size-size;
            v->x=(int32_t)(x/(400.0f/256.0f)*256.0f);
            v->y=(int32_t)(y/1.25f*256.0f);
            v->clip[3]=w2;
            v->s=cs[c]; v->t=ct[c];
        }
    }
}
static void sprite_corners(NitroGx3dScene *sc,float *minx,float *maxx,float *miny,float *maxy)
{
    static NitroGx3dGpuVertex verts[64];
    static NitroGx3dBatch batches[8];
    size_t nb,n,i;
    unsigned lost;
    n=NitroPort_Gx3dBuildBatches(sc,verts,64,batches,8,&nb,&lost);
    *minx=*miny=1e9f;*maxx=*maxy=-1e9f;
    for(i=0;i<n;i++){
        float x=(verts[i].position[0]/verts[i].position[3]+1.0f)*200.0f;   /* (400 pixels across) */
        float y=(1.0f-verts[i].position[1]/verts[i].position[3])*0.5f*240.0f;
        if(x<*minx)*minx=x;
        if(x>*maxx)*maxx=x;
        if(y<*miny)*miny=y;
        if(y>*maxy)*maxy=y;
    }
}
static void test_sprite_texel_a_pixel(void)
{
    NitroGx3dScene *sc=&sSpriteScene;
    float x0,x1,y0,y1;
    memset(sc,0,sizeof(*sc));
    sc->screen_width=400;sc->screen_height=240;
    /* feet at (180.3 + 35.7 / 2, 150.4) */
    sprite_quad(sc,180.3f,150.4f,35.7f,2481011);
    sprite_corners(sc,&x0,&x1,&y0,&y1);
    CHECK(fabsf((x1-x0)-32.0f)<0.01f && fabsf((y1-y0)-32.0f)<0.01f);
    CHECK(fabsf(x0-floorf(x0+0.5f))<0.01f && fabsf(y0-floorf(y0+0.5f))<0.01f);
    CHECK(fabsf((x0+x1)*0.5f-(180.3f+35.7f*0.5f))<=0.5f);
    CHECK(fabsf(y1-150.4f)<=0.5f);
    /* Further from the camera (under Route 206's bridge, 0.85 of a texel a
     * pixel): eased between its own size and a texel a pixel, no jump at
     * either end, never smaller nearer the camera. */
    {
        static const float own[]={0.70f,0.749f,0.751f,0.80f,0.85f,0.899f,0.901f,1.0f,1.199f,1.201f,1.3f,1.399f,1.401f,1.5f};
        float widths[sizeof(own)/sizeof(own[0])];
        unsigned i;
        for(i=0;i<sizeof(own)/sizeof(own[0]);i++){
            sprite_quad(sc,180.3f,150.4f,32.0f*own[i],2481011);
            sprite_corners(sc,&x0,&x1,&y0,&y1);
            widths[i]=x1-x0;
            if(i)CHECK(widths[i]>=widths[i-1]-0.7f);                /* (nearer: never smaller, but for the edges moved out) */
        }
        CHECK(fabsf(widths[1]-widths[2])<1.0f);                       /* 0.75: from its own size */
        CHECK(fabsf(widths[5]-widths[6])<0.3f);                       /* 0.9: to a texel a pixel */
        CHECK(fabsf(widths[6]-32.0f)<0.01f && fabsf(widths[8]-32.0f)<0.01f);
        CHECK(fabsf(widths[8]-widths[9])<0.3f);                       /* 1.2 */
        CHECK(fabsf(widths[11]-widths[12])<1.0f);                     /* 1.4: to its own size */
        CHECK(fabsf(widths[4]-32.0f*(0.75f+0.10f*(0.25f/0.15f)))<0.05f);   /* 0.85: between */
    }
    /* growing out of its ball: half its size, as it was (its edges moved
     * out a little, as every polygon's) */
    sprite_quad(sc,180.3f,150.4f,16.0f,2481011);
    sprite_corners(sc,&x0,&x1,&y0,&y1);
    CHECK(fabsf((x1-x0)-16.0f)<1.0f);
    /* not facing the camera (its corners' depths differ): as it was */
    sprite_quad(sc,180.3f,150.4f,35.7f,2481011);
    sc->triangles[0].v[2].clip[3]=2481111;
    sprite_corners(sc,&x0,&x1,&y0,&y1);
    CHECK(fabsf((x1-x0)-35.7f)<0.5f);
    /* an orthographic camera's scene (the interiors': the room's own
     * polygons all at one depth too): an unlit one (the room's) as it
     * was; a lit one, its whole texture (a person), a texel a pixel */
    sprite_quad(sc,180.3f,150.4f,35.7f,4096);
    sc->projection[15]=4096;
    sprite_corners(sc,&x0,&x1,&y0,&y1);
    CHECK(fabsf((x1-x0)-35.7f)<1.0f && fabsf(x0-180.3f)<0.5f);   /* (its edges moved out a little) */
    sprite_quad(sc,180.3f,150.4f,35.7f,4096);
    sc->triangles[0].polygon_attr|=1u;sc->triangles[1].polygon_attr|=1u;
    sprite_corners(sc,&x0,&x1,&y0,&y1);
    CHECK(fabsf((x1-x0)-32.0f)<0.01f && fabsf(x0-floorf(x0+0.5f))<0.01f);
    sprite_quad(sc,180.3f,150.4f,35.7f,4096);   /* (lit, but a part of its texture) */
    sc->triangles[0].polygon_attr|=1u;sc->triangles[1].polygon_attr|=1u;
    sc->triangles[0].v[0].s=sc->triangles[1].v[0].s=4.0f;
    sprite_corners(sc,&x0,&x1,&y0,&y1);
    CHECK(fabsf(x0-floorf(x0+0.5f))>0.05f || fabsf((x1-x0)-32.0f)>0.5f);
    sc->projection[15]=0;
    /* moving by a fraction of a pixel a frame across (soft, the in-between
     * scenes' finding): on half a pixel across (a 64th on), still whole
     * down; and the other way round */
    sprite_quad(sc,180.55f,150.4f,35.7f,2481011);   /* (feet at 198.4: on 198.5) */
    sc->triangles[0].soft=sc->triangles[1].soft=NITRO_GX3D_SOFT_X;
    sprite_corners(sc,&x0,&x1,&y0,&y1);
    CHECK(fabsf((x1-x0)-32.0f)<0.01f && fabsf((y1-y0)-32.0f)<0.01f);
    CHECK(fabsf(x0-1.0f/64.0f-floorf(x0*2.0f+0.5f)*0.5f)<0.01f && fabsf(x0-floorf(x0+0.5f))>0.3f);
    CHECK(fabsf(y0-floorf(y0+0.5f))<0.01f);
    sprite_quad(sc,180.3f,150.4f,35.7f,2481011);
    sc->triangles[0].soft=sc->triangles[1].soft=NITRO_GX3D_SOFT_Y;
    sprite_corners(sc,&x0,&x1,&y0,&y1);
    CHECK(fabsf(x0-floorf(x0+0.5f))<0.01f);
    CHECK(fabsf(y0-1.0f/64.0f-floorf(y0*2.0f+0.5f)*0.5f)<0.01f);
    /* the half pixel only within a sixth of a pixel of it (soft_place): as
     * a sprite goes by, on half pixels a third of the time (not half),
     * and never more than a third of a pixel from where it is */
    {
        int f,halves=0,steps=60,ok=1;
        for(f=0;f<steps;f++){
            float at=180.0f+(float)f/(float)steps*1.6f,x0b,x1b,y0b,y1b,part;
            sprite_quad(sc,at,150.4f,35.7f,2481011);
            sc->triangles[0].soft=sc->triangles[1].soft=NITRO_GX3D_SOFT_X;
            sprite_corners(sc,&x0,&x1,&y0,&y1);
            part=x0-floorf(x0);
            if(fabsf(part-0.5f-1.0f/64.0f)<0.01f)halves++;
            else if(part>0.01f && part<0.99f)ok=0;
            sprite_quad(sc,at,150.4f,35.7f,2481011);
            sc->triangles[0].soft=sc->triangles[1].soft=0;
            sprite_corners(sc,&x0b,&x1b,&y0b,&y1b);
            if(fabsf(x0-x0b)>0.5f+1.0f/64.0f+0.01f)ok=0;
        }
        CHECK(ok);
        CHECK(halves>=steps/4 && halves<=steps*5/12);
    }
    /* the 1.25x field (192 lines): as it was */
    sprite_quad(sc,180.3f,150.4f,35.7f,2481011);
    sc->screen_height=192;
    sprite_corners(sc,&x0,&x1,&y0,&y1);
    CHECK(fabsf((x1-x0)-32.0f)>1.0f);
}

static void test_shadow_triangles(void)
{
    const NitroGx3dScene *scene;
    int i,whole;
    NitroPort_SetSunShadows(1);
    NitroPort_SetShadowReach(1);
    reset_geometry();
    swap();
    NitroPort_Gx3dScene();                             /* (done, and read) */
    NitroPort_GxDirectWrite(0x29,(1u<<6)|(31u<<16));   /* (only the back drawn) */
    flat_triangle(-3000,3000,-3000,3000);
    NitroPort_GxDirectWrite(0x29,(3u<<6)|(31u<<16));
    flat_triangle(5000,7000,-1000,1000);               /* x 1.2-1.7: off the right */
    flat_triangle(18500,20500,-1000,1000);             /* x 4.5-5.0: beyond reach */
    flat_triangle(2000,6000,-1000,1000);               /* crossing the right side */
    NitroPort_GxDirectWrite(0x29,(1u<<6)|(15u<<16));   /* translucent, facing away */
    flat_triangle(-3000,3000,-3000,3000);
    NitroPort_GxDirectWrite(0x29,(0u<<6)|(31u<<16));   /* drawn on neither side */
    flat_triangle(-3000,3000,-3000,3000);
    swap();
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count>=1);                            /* the crossing one's piece in view */
    for(i=0;i<(int)scene->count;i++)CHECK(scene->triangles[i].v[0].clip[0]<=4096 ||
                                           scene->triangles[i].v[1].clip[0]<=4096);
    CHECK(scene->shadow_count==3);
    whole=0;
    for(i=0;i<(int)scene->shadow_count;i++){
        const NitroGx3dTriangle *tri=&scene->shadow_triangles[i];
        if(tri->v[0].clip[0]==2000 && tri->v[1].clip[0]==6000)whole=1;
        CHECK(((tri->polygon_attr>>16)&31u)==31u);
        CHECK(tri->v[0].clip[3]==4096);
    }
    CHECK(whole);
    CHECK(scene->shadow_triangles[1].v[0].x==(int)(((5000+4096)*256.0/(2*4096))*256+0.5));
    /* box tests: just off the right side passes, far off doesn't */
    NitroPort_GxDirectWrite(0x70,word2(6000,0));
    NitroPort_GxDirectWrite(0x70,word2(0,ONE/8));
    NitroPort_GxDirectWrite(0x70,word2(ONE/8,ONE/8));
    NitroPort_Gx3dRefreshStatus();
    CHECK((read32(0x600)&2)!=0);
    NitroPort_GxDirectWrite(0x70,word2(5*ONE,0));
    NitroPort_GxDirectWrite(0x70,word2(0,ONE/8));
    NitroPort_GxDirectWrite(0x70,word2(ONE/8,ONE/8));
    NitroPort_Gx3dRefreshStatus();
    CHECK((read32(0x600)&2)==0);
    /* off: none kept, and a box just off the side doesn't pass */
    NitroPort_SetSunShadows(0);
    NitroPort_SetShadowReach(0);
    swap();
    NitroPort_Gx3dScene();                             /* (done, and read) */
    NitroPort_GxDirectWrite(0x29,(1u<<6)|(31u<<16));
    flat_triangle(-3000,3000,-3000,3000);
    swap();
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==0);
    CHECK(scene->shadow_count==0);
    NitroPort_GxDirectWrite(0x70,word2(6000,0));
    NitroPort_GxDirectWrite(0x70,word2(0,ONE/8));
    NitroPort_GxDirectWrite(0x70,word2(ONE/8,ONE/8));
    NitroPort_Gx3dRefreshStatus();
    CHECK((read32(0x600)&2)==0);
    /* the sprites' shadows alone (the round shadows' flag, no reach): as
     * off, none kept and no box passed for them (they need nothing off
     * the screen) */
    NitroPort_SetSunShadows(1);
    swap();
    NitroPort_Gx3dScene();
    NitroPort_GxDirectWrite(0x29,(1u<<6)|(31u<<16));
    flat_triangle(-3000,3000,-3000,3000);
    swap();
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==0);
    CHECK(scene->shadow_count==0);
    NitroPort_GxDirectWrite(0x70,word2(6000,0));
    NitroPort_GxDirectWrite(0x70,word2(0,ONE/8));
    NitroPort_GxDirectWrite(0x70,word2(ONE/8,ONE/8));
    NitroPort_Gx3dRefreshStatus();
    CHECK((read32(0x600)&2)==0);
    NitroPort_SetSunShadows(0);
}
/* A wider view (NitroPort_Gx3dSetWideView): x scaled by 256/320, so a
 * vertex at x = 1.2 (out of view) is in view at 0.96, and one at 0.5 is
 * drawn at 0.4 (the display stretches it back to where it was); the clip
 * matrix the game reads back isn't scaled; box tests pass what the wider
 * view shows; a narrower viewport keeps the game's view. */
static void test_wide_view(void)
{
    const NitroGx3dScene *scene;
    int32_t xs[3];
    unsigned i,k;
    reset_geometry();
    NitroPort_Gx3dSetWideView(320);
    NitroPort_GxDirectWrite(0x40,0);
    vertex(2048,-3000,0);vertex(4915,-3000,0);vertex(0,3000,0);  /* x 0.5, 1.2, 0 */
    NitroPort_GxDirectWrite(0x41,0);
    swap();
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==1);   /* nothing clipped away */
    for(i=0;i<3;i++)xs[i]=-1;
    if(scene->count==1)for(k=0;k<3;k++)xs[k]=scene->triangles[0].v[k].x;
    /* screen x (1/256 pixel) of x = 0.4, 0.96, 0 */
    /* (within 1/64 pixel: the scale is 4.12 fixed point) */
    CHECK(abs(xs[0]-(int32_t)((0.4+1)/2*256*256+0.5))<=4);
    CHECK(abs(xs[1]-(int32_t)((0.96+1)/2*256*256+0.5))<=4);
    CHECK(xs[2]==128*256);
    CHECK(clip_result(0)==ONE);   /* the game's clip matrix: still identity */
    /* A box just right of the DS's view, within the wider one. */
    NitroPort_GxDirectWrite(0x70,word2(4300,0));
    NitroPort_GxDirectWrite(0x70,word2(0,ONE/8));
    NitroPort_GxDirectWrite(0x70,word2(ONE/8,ONE/8));
    NitroPort_Gx3dRefreshStatus();
    CHECK((read32(0x600)&2)!=0);
    NitroPort_GxDirectWrite(0x70,word2(5200,0));   /* beyond the wider view too */
    NitroPort_GxDirectWrite(0x70,word2(0,ONE/8));
    NitroPort_GxDirectWrite(0x70,word2(ONE/8,ONE/8));
    NitroPort_Gx3dRefreshStatus();
    CHECK((read32(0x600)&2)==0);
    /* A viewport of half the width: the game's own view. */
    NitroPort_GxDirectWrite(0x60,0xbf7f0000u);   /* 0,0 to 127,191 */
    NitroPort_GxDirectWrite(0x40,0);
    vertex(2048,-3000,0);vertex(4915,-3000,0);vertex(0,3000,0);
    NitroPort_GxDirectWrite(0x41,0);
    swap();
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count>=1);
    if(scene->count>=1){
        int found=0;
        for(k=0;k<3;k++)found|=scene->triangles[0].v[k].x==(int32_t)((0.5+1)/2*128*256+0.5);
        CHECK(found);   /* x = 0.5 drawn at 0.5 of the viewport */
    }
    NitroPort_Gx3dSetWideView(256);
    reset_geometry();
}
static void test_bg0_composition(void)
{
    /* The original GX display setup chooses the 3D engine for BG0.
     * The existing 2D compositor, not a bespoke 3D overlay, must show it. */
    /* The compositor operates on virtual DS registers. Set a minimal
     * known-good synthetic display state (engine A on, graphics display,
     * BG0 visible, and its source set to 3D). Dedicated 2D tests exercise
     * GX_Init / GX_SetGraphicsMode separately. */
    {
        const uint32_t disp = (1u << 16) | (1u << 8) | (1u << 3);
        memset(NitroPort_IoReg, 0, 0x80);
        memcpy(NitroPort_IoReg, &disp, sizeof(disp));
        NitroPort_IoReg[0x304] |= 2u;
    }
    reset_geometry();
    triangle(0,RGB(0,0,31));
    swap();
    NitroPort_Render2D(0,pixels);
    CHECK((pixels[96*256+128]&0x7fff)==RGB(0,0,31));
    CHECK((pixels[96*256+128]&0x8000)==0); /* final 2D RGB555 */
}
static void test_clear_and_status(void)
{
    reset_geometry();
    NitroPort_IoReg[0x350]=31;
    NitroPort_IoReg[0x352]=31; /* clear alpha 31 */
    NitroPort_IoReg[0x354]=0xff;
    NitroPort_IoReg[0x355]=0x7f;
    swap();
    NitroPort_Gx3dRasterize(pixels,depths);
    CHECK(pixels[5*256+5]==(0x8000|31));
    CHECK(depths[0]==0x7fff*0x200u);
    memset(NitroPort_IoReg+0x350,0,6);
}

/* This is the ORIGINAL NitroSystem gecom.c function, compiled into this test
 * from the freshly bootstrapped (and port-patched) upstream source. Its
 * implementation does a raw reg_G3X_GXFIFO = op before MI_CpuSend32. */
extern void NNS_G3dGeBufferOP_N(u32 op, const u32 *args, u32 count);
extern void NNS_G3dGeSendDL(const void *data, u32 bytes);

static void test_cpu_fifo_writes(void)
{
    /* The two packed words form COLOR, BEGIN, three VTX_16s, END, SWAP.
     * No decoder entrypoint is called by this test. */
    static const u32 words[] = {
        0x23234020u, RGB(31,0,0), 0,
        0, 0, 0, 0, /* filled with vertices immediately below */
        0x00504123u, 0, 0, 0
    };
    u32 stream[11];
    const NitroGx3dScene *scene;
    memcpy(stream,words,sizeof(stream));
    stream[3]=word2(-3000,-3000);stream[4]=0;
    stream[5]=word2(3000,-3000);stream[6]=0;
    stream[8]=word2(0,3000);stream[9]=0;stream[10]=0;

    reset_geometry();
    MI_CpuSend32(stream,(volatile void *)&reg_G3X_GXFIFO,sizeof(stream));
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==1);
    if(scene->count)CHECK(scene->triangles[0].v[0].clip[0]==-3000);

    reset_geometry();
    /* Covers the direct store in NitroSystem's NNS_G3dGeBufferOP_N. */
    NNS_G3dGeBufferOP_N(stream[0],stream+1,6);
    NNS_G3dGeBufferOP_N(stream[7],stream+8,3);
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==1);
    if(scene->count)CHECK(scene->triangles[0].v[0].clip[0]==-3000);

    reset_geometry();
    /* NNS_G3dGeSendDL chooses CPU-send for short display lists. */
    NNS_G3dGeSendDL(stream,sizeof(stream));
    CHECK(NitroPort_Gx3dScene()->count==1);

    reset_geometry();
    {
        u32 delta[3]={ONE,0,0};
        MI_CpuSend32(delta,(volatile void *)&reg_G3_MTX_TRANS,sizeof(delta));
        CHECK(clip_result(12)==ONE);
    }
}

static void emit_normal_triangle(uint32_t normal)
{
    NitroPort_GxDirectWrite(0x40,0);
    NitroPort_GxDirectWrite(0x21,normal);
    vertex(-3000,-3000,0);
    vertex(3000,-3000,0);
    vertex(0,3000,0);
    NitroPort_GxDirectWrite(0x41,0);
    swap();
}

/* The normals' colours kept (64 of them): a normal seen before in the
 * scene has the colour it would have alone, but not past what changes it
 * (the polygon's lights at BEGIN_VTXS, the vector matrix); a projection
 * matrix command keeps them. */
static void lit_setup(int flipped)
{
    reset_geometry();
    NitroPort_GxDirectWrite(0x30,RGB(31,31,31)|((u32)RGB(4,0,0)<<16));
    NitroPort_GxDirectWrite(0x31,(u32)RGB(0,0,3)<<16);
    NitroPort_GxDirectWrite(0x33,RGB(31,31,31));
    NitroPort_GxDirectWrite(0x32,(0x3E0u<<10)|(0x1C0u<<20));   /* y -32, z -64 (of 512) */
    if(flipped){
        static const int32_t flip[9]={ONE,0,0, 0,-ONE,0, 0,0,-ONE};
        unsigned i;
        NitroPort_GxDirectWrite(0x10,2);
        for(i=0;i<9;i++)NitroPort_GxDirectWrite(0x1a,(u32)flip[i]);
    }
}
static void lit_triangle(uint32_t normal,uint32_t attr,int x)
{
    NitroPort_GxDirectWrite(0x29,attr);
    NitroPort_GxDirectWrite(0x40,0);
    NitroPort_GxDirectWrite(0x21,normal);
    vertex(x-500,-500,0);
    vertex(x+500,-500,0);
    vertex(x,500,0);
    NitroPort_GxDirectWrite(0x41,0);
}
static uint16_t lit_alone(uint32_t normal,uint32_t attr,int flipped)
{
    const NitroGx3dScene *scene;
    lit_setup(flipped);
    lit_triangle(normal,attr,0);
    swap();
    scene=NitroPort_Gx3dScene();
    return scene->count==1?scene->triangles[0].v[0].color:0xFFFFu;
}
static void test_normals_kept(void)
{
    const u32 on=1u|(3u<<6)|(31u<<16), off=(3u<<6)|(31u<<16);
    const uint32_t n1=(0x0C0u<<10)|(0x220u<<20), n2=(0x220u<<20), n3=(0x090u)|(0x260u<<20);   /* (towards the light) */
    const uint16_t a=lit_alone(n1,on,0), b=lit_alone(n2,on,0), c=lit_alone(n3,on,0);
    const uint16_t e=lit_alone(n1,off,0), f=lit_alone(n1,on,1);
    const uint16_t want[7]={a,b,c,a,e,a,f};
    const NitroGx3dScene *scene;
    unsigned i;
    CHECK(a!=b && a!=c && a!=e && a!=f);     /* (each is something else) */
    lit_setup(0);
    lit_triangle(n1,on,-3000);
    lit_triangle(n2,on,-2000);
    lit_triangle(n3,on,-1000);
    lit_triangle(n1,on,0);                   /* seen before */
    lit_triangle(n1,off,1000);               /* its lights off */
    NitroPort_GxDirectWrite(0x10,0);         /* a projection command: kept */
    NitroPort_GxDirectWrite(0x15,0);
    NitroPort_GxDirectWrite(0x10,2);
    lit_triangle(n1,on,2000);
    {
        static const int32_t flip[9]={ONE,0,0, 0,-ONE,0, 0,0,-ONE};
        for(i=0;i<9;i++)NitroPort_GxDirectWrite(0x1a,(u32)flip[i]);
    }
    lit_triangle(n1,on,3000);                /* the vector matrix turned */
    swap();
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==7);
    /* (in the scene's order: by x, left to right) */
    for(i=0;i<scene->count && i<7;i++){
        int32_t x=scene->triangles[i].v[0].clip[0];
        unsigned j,k;
        for(j=1;j<3;j++)if(scene->triangles[i].v[j].clip[0]<x)x=scene->triangles[i].v[j].clip[0];
        k=(unsigned)((x+3500)/1000);
        if(k<7)CHECK(scene->triangles[i].v[0].color==want[k]);
        else CHECK(0);
    }
}
static void test_light_material_and_vectors(void)
{
    const NitroGx3dScene *scene;
    const u32 forwardNormal=(511u<<20);
    const u32 rearLight=(512u<<20); /* signed 10-bit -512 */
    const u32 enabled=(1u)|(3u<<6)|(31u<<16);
    unsigned i;
    reset_geometry();
    /* Ambient is only added for ENABLED lights, and is modulated by their
     * light colour. No enabled lights means emission alone. */
    NitroPort_GxDirectWrite(0x30,(u32)RGB(31,0,0)<<16);
    NitroPort_GxDirectWrite(0x31,(u32)RGB(0,0,5)<<16);
    emit_normal_triangle(forwardNormal);
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==1);
    if(scene->count)CHECK(scene->triangles[0].v[0].color==RGB(0,0,5));

    reset_geometry();
    NitroPort_GxDirectWrite(0x29,enabled);
    NitroPort_GxDirectWrite(0x30,(u32)RGB(31,0,0)<<16);
    NitroPort_GxDirectWrite(0x31,(u32)RGB(0,0,5)<<16);
    NitroPort_GxDirectWrite(0x33,RGB(0,0,31)); /* blue light, red ambient */
    emit_normal_triangle(forwardNormal);
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==1);
    if(scene->count)CHECK(scene->triangles[0].v[0].color==RGB(0,0,5));

    /* Transform a +Z light through the *current* directional matrix,
     * then reset it before transforming the +Z normal. The result is
     * illuminated ONLY if LIGHT_VECTOR stored the rotated -Z direction. */
    reset_geometry();
    NitroPort_GxDirectWrite(0x29,enabled);
    NitroPort_GxDirectWrite(0x30,RGB(31,0,0));
    NitroPort_GxDirectWrite(0x33,RGB(31,31,31));
    NitroPort_GxDirectWrite(0x10,2);
    {
        static const int32_t flip[9]={
            ONE,0,0, 0,ONE,0, 0,0,-ONE
        };
        for(i=0;i<9;i++)NitroPort_GxDirectWrite(0x1a,(u32)flip[i]);
    }
    NitroPort_GxDirectWrite(0x32,511u<<20); /* input +Z, stored -Z */
    NitroPort_GxDirectWrite(0x15,0); /* back to identity for normal */
    emit_normal_triangle(forwardNormal);
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==1);
    if(scene->count)CHECK((scene->triangles[0].v[0].color&31u)>20u);

    /* A zero shininess table blocks specular, a full table restores it.
     * Diffuse and ambient are zero, so only the specular path may be red. */
    for(i=0;i<2;i++){
        unsigned j;
        reset_geometry();
        NitroPort_GxDirectWrite(0x29,enabled);
        NitroPort_GxDirectWrite(0x30,0);
        NitroPort_GxDirectWrite(0x31,0x8000u|RGB(31,0,0));
        NitroPort_GxDirectWrite(0x32,rearLight);
        NitroPort_GxDirectWrite(0x33,RGB(31,31,31));
        for(j=0;j<32;j++)NitroPort_GxDirectWrite(0x34,i?0xffffffffu:0u);
        emit_normal_triangle(forwardNormal);
        scene=NitroPort_Gx3dScene();
        CHECK(scene->count==1);
        if(scene->count){
            uint16_t red=scene->triangles[0].v[0].color&31u;
            CHECK(i?red>20u:red==0u);
        }
    }
}

static void test_texture_matrix_modes(void)
{
    const NitroGx3dScene *scene;
    reset_geometry();
    NitroPort_GxDirectWrite(0x10,3); /* texture matrix */
    NitroPort_GxDirectWrite(0x15,0);
    NitroPort_GxDirectWrite(0x1b,2*ONE);
    NitroPort_GxDirectWrite(0x1b,3*ONE);
    NitroPort_GxDirectWrite(0x1b,ONE);
    NitroPort_GxDirectWrite(0x2a,1u<<30); /* TEXCOORD source */
    G3_TexCoord(ONE,2*ONE);
    triangle(0,RGB(31,31,31));swap();
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==1);
    if(scene->count){
        CHECK(scene->triangles[0].v[0].s==2.0f);
        CHECK(scene->triangles[0].v[0].t==6.0f);
    }

    reset_geometry();
    NitroPort_GxDirectWrite(0x2a,2u<<30); /* NORMAL source */
    G3_TexCoord(0,0);
    emit_normal_triangle(511u);
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==1);
    if(scene->count)CHECK(scene->triangles[0].v[0].s>=0.9f &&
                          scene->triangles[0].v[0].s<=1.0f);

    reset_geometry();
    NitroPort_GxDirectWrite(0x2a,3u<<30); /* VERTEX source */
    G3_TexCoord(0,0);
    NitroPort_GxDirectWrite(0x40,0);
    vertex(ONE,0,0);
    vertex(0,ONE,0);
    vertex(-ONE,0,0);
    NitroPort_GxDirectWrite(0x41,0);
    swap();
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==1);
    if(scene->count)CHECK(scene->triangles[0].v[0].s==1.0f);
}

static void test_latched_polygon_attributes(void)
{
    const NitroGx3dScene *scene;
    const u32 opaque=(3u<<6)|(31u<<16), translucent=(3u<<6)|(16u<<16);
    reset_geometry();
    NitroPort_GxDirectWrite(0x29,opaque);
    NitroPort_GxDirectWrite(0x40,0);
    NitroPort_GxDirectWrite(0x29,translucent); /* applies at NEXT begin */
    vertex(-3000,-3000,0);vertex(3000,-3000,0);vertex(0,3000,0);
    NitroPort_GxDirectWrite(0x41,0);
    NitroPort_GxDirectWrite(0x40,0);
    vertex(-3000,-3000,500);vertex(3000,-3000,500);vertex(0,3000,500);
    NitroPort_GxDirectWrite(0x41,0);
    swap();
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==2);
    if(scene->count==2){
        CHECK(scene->triangles[0].polygon_attr==opaque);
        CHECK(scene->triangles[1].polygon_attr==translucent);
    }
}

static void test_viewport_and_immediate_texture_state(void)
{
    const NitroGx3dScene *scene;
    reset_geometry();
    triangle(0,RGB(31,31,31));
    swap();
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==1);
    /* Viewport X=0..255 has width 256 (inclusive endpoint). */
    if(scene->count)CHECK(scene->triangles[0].v[2].x==128*256);

    reset_geometry();
    NitroPort_GxDirectWrite(0x40,0);
    /* Unlike POLYGON_ATTR, texture parameters apply during BEGIN. */
    NitroPort_GxDirectWrite(0x2a,(4u<<26));
    NitroPort_GxDirectWrite(0x2b,42u);
    vertex(-3000,-3000,0);vertex(3000,-3000,0);vertex(0,3000,0);
    NitroPort_GxDirectWrite(0x41,0);
    swap();
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==1);
    if(scene->count){
        CHECK(scene->triangles[0].texture_param==(4u<<26));
        CHECK(scene->triangles[0].palette_base==42u);
    }
}

static void test_stack_vec_and_result_refresh(void)
{
    unsigned i;
    uint32_t marker=0x12345678u;
    reset_geometry();
    for(i=0;i<31;i++)NitroPort_GxDirectWrite(0x11,0);
    CHECK(((uint32_t)read32(0x600)&0x8000u)==0);
    CHECK((((uint32_t)read32(0x600)>>8)&31u)==31u);
    NitroPort_GxDirectWrite(0x12,1u); /* pop 31 -> 30, stored slot 30 */
    CHECK((((uint32_t)read32(0x600)>>8)&31u)==30u);
    CHECK(((uint32_t)read32(0x600)&0x8000u)==0u);
    NitroPort_GxDirectWrite(0x11,0); /* allowed push to 31 again */
    NitroPort_GxDirectWrite(0x11,0); /* overflow at 31 */
    CHECK(((uint32_t)read32(0x600)&0x8000u)!=0);

    reset_geometry();
    NitroPort_GxDirectWrite(0x72,511u); /* X: 511/512 in 4.12 */
    CHECK((uint16_t)read32(0x630)==4088u);
    memcpy(NitroPort_IoReg+0x640,&marker,sizeof(marker));
    for(i=0;i<100;i++)NitroPort_GxFifoWord(0); /* NOP, no matrix changes */
    CHECK((uint32_t)read32(0x640)==marker);
    NitroPort_GxDirectWrite(0x15,0); /* a matrix change: the SDK reads the new one */
    CHECK(clip_result(0)==ONE);
}

static void test_translucency_and_scene_limits(void)
{
    const NitroGx3dScene *scene;
    unsigned i;
    reset_geometry();
    /* The scene below is W-buffered: depth is W, so give W the distance
     * (W = z + 2.0) for "near" and "far" to mean something. */
    {
        static const uint32_t proj[16]={ONE,0,0,0, 0,ONE,0,0, 0,0,ONE,ONE, 0,0,0,2*ONE};
        unsigned k;
        NitroPort_GxDirectWrite(0x10,0);
        for(k=0;k<16;k++)NitroPort_GxDirectWrite(0x16,proj[k]);
        NitroPort_GxDirectWrite(0x10,2);
    }
    NitroPort_IoReg[0x60]|=8u; /* DISP3DCNT alpha blend */
    NitroPort_GxDirectWrite(0x29,(3u<<6)|(16u<<16));
    triangle(-1200,RGB(0,0,31)); /* translucent near object, submitted first */
    NitroPort_GxDirectWrite(0x29,(3u<<6)|(31u<<16));
    triangle(1200,RGB(0,31,0)); /* opaque far object, submitted second */
    NitroPort_GxDirectWrite(0x50,2); /* W-buffer flag lives on scene */
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==2);
    CHECK(scene->swap_param==2u);
    NitroPort_Gx3dRasterize(pixels,NULL);
    {
        uint16_t col=pixels[96*256+128];
        CHECK(((col>>10)&31u)>0u); /* blended blue source */
        CHECK(((col>>5)&31u)>0u);  /* opaque green behind it */
    }
    NitroPort_IoReg[0x60]&=(uint8_t)~8u;
    NitroPort_Gx3dRasterize(pixels,NULL);
    CHECK(((pixels[96*256+128]>>10)&31u)==31u);
    CHECK(((pixels[96*256+128]>>5)&31u)==0u);

    /* A translucent pixel doesn't write depth (attribute bit 11 clear),
     * even over an opaque one: the DS keeps the larger alpha for the
     * pixel, but that doesn't make the translucent pixel opaque. A second
     * translucent polygon behind the first but in front of the opaque one
     * still shows. (The intro's tunnel walls depend on this.) */
    reset_geometry();
    {
        static const uint32_t proj[16]={ONE,0,0,0, 0,ONE,0,0, 0,0,ONE,ONE, 0,0,0,2*ONE};
        unsigned k;
        NitroPort_GxDirectWrite(0x10,0);
        for(k=0;k<16;k++)NitroPort_GxDirectWrite(0x16,proj[k]);
        NitroPort_GxDirectWrite(0x10,2);
    }
    NitroPort_IoReg[0x60]|=8u;
    NitroPort_GxDirectWrite(0x29,(3u<<6)|(31u<<16));
    triangle(1200,RGB(0,31,0));                      /* opaque, far */
    NitroPort_GxDirectWrite(0x29,(3u<<6)|(16u<<16)|(1u<<24));
    triangle(-1200,RGB(0,0,31));                     /* translucent, near */
    NitroPort_GxDirectWrite(0x29,(3u<<6)|(16u<<16)|(2u<<24));
    triangle(0,RGB(31,0,0));                         /* translucent, between */
    NitroPort_GxDirectWrite(0x50,2);
    NitroPort_Gx3dRasterize(pixels,NULL);
    CHECK((pixels[96*256+128]&31u)>0u);              /* the red one shows */
    NitroPort_IoReg[0x60]&=(uint8_t)~8u;

    /* A translucent pixel isn't drawn over a translucent pixel of the same
     * polygon ID: overlapping parts of one model don't add up. */
    reset_geometry();
    NitroPort_IoReg[0x60]|=8u;
    NitroPort_GxDirectWrite(0x29,(3u<<6)|(16u<<16)|(5u<<24));
    triangle(0,RGB(31,0,0));                         /* translucent red, ID 5 */
    NitroPort_GxDirectWrite(0x29,(3u<<6)|(16u<<16)|(5u<<24));
    triangle(0,RGB(0,0,31));                         /* blue, same ID: not drawn */
    swap();
    NitroPort_Gx3dRasterize(pixels,NULL);
    CHECK((pixels[96*256+128]&31u)>0u);
    CHECK(((pixels[96*256+128]>>10)&31u)==0u);
    reset_geometry();
    NitroPort_GxDirectWrite(0x29,(3u<<6)|(16u<<16)|(5u<<24));
    triangle(0,RGB(31,0,0));
    NitroPort_GxDirectWrite(0x29,(3u<<6)|(16u<<16)|(6u<<24));
    triangle(0,RGB(0,0,31));                         /* another ID: blends */
    swap();
    NitroPort_Gx3dRasterize(pixels,NULL);
    CHECK(((pixels[96*256+128]>>10)&31u)>0u);
    NitroPort_IoReg[0x60]&=(uint8_t)~8u;

    reset_geometry();
    for(i=0;i<2049u;i++)triangle(0,RGB(31,0,0));
    swap();
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==NITRO_GX3D_MAX_POLYGONS);
    CHECK(scene->dropped>0);

    /* Polygons outside the view take no polygon RAM on the DS: a big map
     * that's mostly off-screen doesn't push out what's drawn after it. */
    reset_geometry();
    NitroPort_GxDirectWrite(0x10,2);
    NitroPort_GxDirectWrite(0x1c,20*ONE); /* far off to the right */
    NitroPort_GxDirectWrite(0x1c,0);
    NitroPort_GxDirectWrite(0x1c,0);
    for(i=0;i<2100u;i++)triangle(0,RGB(31,0,0));
    NitroPort_GxDirectWrite(0x15,0);
    triangle(0,RGB(0,31,0));
    swap();
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==1);
    CHECK(scene->dropped==0);
}

/* The same tests with the geometry engine on a thread of its own. */
static sem_t sWorkerSem, sProducerSem, sGate;
static volatile int sRunning = 1, sHold;
/* With sHold set, the thread stops when next woken (until sGate). */
static void wait_worker(void *c){(void)c;sem_wait(&sWorkerSem);while(sHold)sem_wait(&sGate);}
static void wake_worker(void *c){(void)c;sem_post(&sWorkerSem);}
static void wait_producer(void *c){(void)c;sem_wait(&sProducerSem);}
static void wake_producer(void *c){(void)c;sem_post(&sProducerSem);}
static void *geometry_thread(void *unused)
{
    (void)unused;
    NitroPort_Gx3dThreadMain(&sRunning);
    return NULL;
}
/* Edge marking (DISP3DCNT bit 5) in the reference rasterizer and in the
 * PC's stand-in for the GPU path: an opaque triangle of polygon ID 8 over
 * an opaque quad of ID 0 that it doesn't cover all of, the rear plane ID
 * 63 (see-through). The triangle's outline in ID 8's colour where the quad
 * is behind it; the quad's where the rear plane is (round its outside). */
static uint16_t gpuPixels[256*192];
static void test_edge_marking(void)
{
    static const uint16_t colors[8]={0x0421,0x0842,0x0c63,0x1084,0x14a5,0x18c6,0x1ce7,0x2108};
    uint16_t *images[2]={pixels,gpuPixels};
    int k,which;
    reset_geometry();
    for(k=0;k<8;k++){NitroPort_IoReg[0x330+k*2]=(uint8_t)colors[k];NitroPort_IoReg[0x331+k*2]=(uint8_t)(colors[k]>>8);}
    NitroPort_IoReg[0x350]=0;NitroPort_IoReg[0x351]=0;NitroPort_IoReg[0x352]=0;
    NitroPort_IoReg[0x353]=63;                                   /* rear plane ID */
    NitroPort_IoReg[0x60]|=0x20u;                                /* edge marking */
    NitroPort_GxDirectWrite(0x29,(3u<<6)|(31u<<16)|(0u<<24));
    quad(1200,RGB(0,31,0));
    NitroPort_GxDirectWrite(0x29,(3u<<6)|(31u<<16)|(8u<<24));
    NitroPort_GxDirectWrite(0x20,RGB(31,0,0));
    NitroPort_GxDirectWrite(0x40,0);
    vertex(-1500,-1500,-1200);vertex(1500,-1500,-1200);vertex(0,1500,-1200);
    NitroPort_GxDirectWrite(0x41,0);
    swap();
    NitroPort_Gx3dRasterize(pixels,NULL);
    NitroPort_Gx3dSimulateGpu(NitroPort_Gx3dScene(),gpuPixels);
    for(which=0;which<2;which++){
        const uint16_t *img=images[which];
        int x,first=-1,quadFirst=-1;
        /* Row 120, crossing both. */
        for(x=0;x<256;x++)if((img[120*256+x]&0x8000)&&quadFirst<0)quadFirst=x;
        for(x=0;x<256;x++)if((img[120*256+x]&0x7fff)==RGB(31,0,0)){first=x;break;}
        CHECK(quadFirst>0 && first>quadFirst);
        if(first>quadFirst && quadFirst>0){
            CHECK((img[120*256+quadFirst]&0x7fff)==colors[0]);   /* quad's outline */
            CHECK((img[120*256+quadFirst+1]&0x7fff)==RGB(0,31,0));
            CHECK((img[120*256+first-1]&0x7fff)==colors[1]);     /* triangle's */
            CHECK((img[120*256+first-2]&0x7fff)==RGB(0,31,0));   /* quad behind: not */
        }
        CHECK((img[96*256+128]&0x7fff)==RGB(31,0,0));            /* inside */
        CHECK((img[0]&0x8000)==0);                               /* rear plane */
    }
    NitroPort_IoReg[0x60]&=(uint8_t)~0x20u;
    NitroPort_IoReg[0x353]=0;
}

/* --- Edge marking with fewer polygons (NitroPort_Gx3dPruneEdges) ---
 * A model of the GPU's outline passes (port_gx3d_pica.c, mark_edges): the
 * vertex program's 3D shift, NitroPort_PicaViewMatrix's matrix, the
 * framebuffer turned a quarter turn, pixel centres, depth and stencil, the
 * scissor test. Each pixel's outlines (how many draws marked it, and which
 * triangles) must come out the same with every triangle drawn in every
 * pass as with the pruned lists. */
#define PM_MAXV 9000
#define PM_MAXB 64
#define PM_W 400
#define PM_H 240
static struct {
    NitroGx3dGpuVertex v[PM_MAXV];
    NitroGx3dBatch b[PM_MAXB];
    uint8_t role[PM_MAXB];
    size_t nv,nb;
} sPm;
static uint16_t sPmIdx[3*PM_MAXV];
static NitroGx3dPruneList sPmLists[PM_MAXB];
static float sPmDepth[PM_W*PM_H];
static uint8_t sPmId[PM_W*PM_H];
static uint16_t sPmCount[2][PM_W*PM_H];
static uint32_t sPmSum[2][PM_W*PM_H];
static void pm_batch(unsigned id,int role)
{
    NitroGx3dBatch *b=&sPm.b[sPm.nb];
    memset(b,0,sizeof(*b));
    b->first=(uint32_t)sPm.nv;
    b->polygon_attr=(id<<24)|(31u<<16);
    sPm.role[sPm.nb++]=(uint8_t)role;
}
/* A triangle at DS screen pixels (x, y), each corner's w, at depth z
 * (0..1), its edges moved out as NitroPort_Gx3dBuildBatches does. */
static void pm_tri(float x0,float y0,float x1,float y1,float x2,float y2,const float w[3],float z)
{
    float x[3]={x0,x1,x2},y[3]={y0,y1,y2},dx[3],dy[3];
    int k;
    NitroPort_Gx3dExpandTriangle(x,y,dx,dy);
    for(k=0;k<3;k++){
        NitroGx3dGpuVertex *v=&sPm.v[sPm.nv++];
        memset(v,0,sizeof(*v));
        v->position[0]=((x[k]+dx[k])/128.0f-1.0f)*w[k];
        v->position[1]=(1.0f-(y[k]+dy[k])/96.0f)*w[k];
        v->position[2]=z*w[k];
        v->position[3]=w[k];
    }
    sPm.b[sPm.nb-1].count+=3;
}
/* The ground's w at a DS row: far at the top. */
static float pm_w(float y){return 4.0f-2.6f*y/192.0f;}
static void pm_quad(float x0,float y0,float x1,float y1,float z,float wq)
{
    float w[3];
    w[0]=w[1]=w[2]=wq>0?wq:0;
    if(wq>0){
        pm_tri(x0,y0,x1,y0,x1,y1,w,z);
        pm_tri(x0,y0,x1,y1,x0,y1,w,z);
    }else{
        float wa[3]={pm_w(y0),pm_w(y0),pm_w(y1)},wb[3]={pm_w(y0),pm_w(y1),pm_w(y1)};
        pm_tri(x0,y0,x1,y0,x1,y1,wa,z);
        pm_tri(x0,y0,x1,y1,x0,y1,wb,z);
    }
}
static uint32_t pm_rand(uint32_t *s){*s=*s*1664525u+1013904223u;return *s>>8;}
static float pm_frand(uint32_t *s,float lo,float hi){return lo+(hi-lo)*(float)(pm_rand(s)&0xffff)/65535.0f;}
/* A town (kind 0): the ground (ID 0) in tiles over the whole DS screen, a
 * tile left out (the rear plane through it), houses (ID 8), a tree with
 * see-through texels (ID 16), people (ID 2), a sign of opaque texels on a
 * translucent polygon (ID 32), smoke (translucent: no outlines). A route
 * (1): the ground, a few trees and people. 2 and 3: the town, and random
 * triangles of IDs 0 and 8 all over it. */
static void pm_scene(int kind,uint32_t seed)
{
    int tx,ty,i,extra=kind>=2?150:0;
    sPm.nv=sPm.nb=0;
    pm_batch(0,NITRO_GX3D_PRUNE_SOLID);
    for(ty=0;ty<12;ty++)for(tx=0;tx<16;tx++){
        if(kind!=1&&tx==11&&ty==7)continue;
        pm_quad(tx*16.0f,ty*16.0f,tx*16.0f+16,ty*16.0f+16,0.8f-ty*0.02f,0);
    }
    if(kind==1){
        pm_batch(16,NITRO_GX3D_PRUNE_SHAPE);
        pm_quad(40,30,60,60,0.5f,3.2f);
        pm_quad(180,90,200,120,0.4f,2.2f);
        pm_batch(2,NITRO_GX3D_PRUNE_SOLID);
        pm_quad(120,100,130,118,0.3f,2.0f);
        pm_quad(124,150,134,168,0.3f,1.4f);
        return;
    }
    pm_batch(8,NITRO_GX3D_PRUNE_SOLID);
    pm_quad(30,40,90,100,0.5f,2.5f);
    pm_quad(150,20,230,70,0.55f,3.0f);
    pm_quad(-0.0f,120,40,180,0.45f,1.6f);   /* at the left edge */
    pm_batch(16,NITRO_GX3D_PRUNE_SHAPE);
    pm_quad(100,110,130,150,0.4f,1.8f);
    pm_batch(2,NITRO_GX3D_PRUNE_SOLID);
    pm_quad(60,130,70,150,0.3f,1.5f);
    pm_quad(250,60,256,75,0.3f,2.2f);       /* at the right edge */
    pm_batch(32,NITRO_GX3D_PRUNE_SHAPE);
    pm_quad(200,150,220,165,0.35f,1.4f);
    pm_batch(40,NITRO_GX3D_PRUNE_OUT);
    pm_quad(180,100,200,120,0.2f,1.5f);
    if(extra){
        pm_batch(0,NITRO_GX3D_PRUNE_SOLID);
        for(i=0;i<extra;i++){
            float x=pm_frand(&seed,0,240),y=pm_frand(&seed,0,176),s=pm_frand(&seed,2,24);
            float w[3]={pm_frand(&seed,1.2f,4),pm_frand(&seed,1.2f,4),pm_frand(&seed,1.2f,4)};
            if(i==extra/2)pm_batch(8,NITRO_GX3D_PRUNE_SOLID);
            pm_tri(x,y,x+s,y+pm_frand(&seed,0,s),x+pm_frand(&seed,0,s),y+s,w,pm_frand(&seed,0.1f,0.9f));
        }
    }
}
/* Where a vertex lands on the render target (pixels), as the GPU puts it:
 * the vertex program's shift, then NitroPort_PicaViewMatrix's rows. */
static int sPmScreenW;
static unsigned sPmMarked;
static void pm_target(const NitroGx3dGpuVertex *v,const float rect[4],float stereo,float conv,
                      float *tx,float *ty,float *depth)
{
    float x=v->position[0],y=v->position[1],w=v->position[3],W=(float)sPmScreenW,H=(float)PM_H,ox,oy;
    if(1.0001f<w){float s=w-conv;if(s<-w)s=-w;x+=stereo*s;}
    ox=((rect[3]-rect[1])/H)*y+(1.0f-(rect[1]+rect[3])/H)*w;
    oy=(-(rect[2]-rect[0])/W)*x+(1.0f-(rect[0]+rect[2])/W)*w;
    *tx=(ox/w+1.0f)*0.5f*H;
    *ty=(oy/w+1.0f)*0.5f*W;
    *depth=v->position[2]/w;
}
static uint32_t pm_mix(uint32_t t){t=(t+1u)*2654435761u;return t^(t>>15);}
/* A triangle drawn in a pass: A (into the depth/ID buffer) or B (marking
 * outlines), its pixels within the scissor (target pixels; NULL: off). */
static void pm_draw(int pass,size_t first,const float rect[4],int dx,int dy,float stereo,float conv,
                    const unsigned *scissor,int slot)
{
    const NitroGx3dGpuVertex *v=&sPm.v[first];
    int H=PM_H,W=sPmScreenW,k,i,j,i0,i1,j0,j1;
    float tx[3],ty[3],dz[3],area;
    size_t b;
    unsigned id=0;
    int role=0;
    for(b=0;b<sPm.nb;b++)if(first>=sPm.b[b].first&&first<sPm.b[b].first+sPm.b[b].count){
        id=(sPm.b[b].polygon_attr>>24)&63u;role=sPm.role[b];
    }
    for(k=0;k<3;k++){
        float r[4]={rect[0]+dx,rect[1]+dy,rect[2]+dx,rect[3]+dy};
        pm_target(&v[k],r,stereo,conv,&tx[k],&ty[k],&dz[k]);
    }
    area=(tx[1]-tx[0])*(ty[2]-ty[0])-(tx[2]-tx[0])*(ty[1]-ty[0]);
    if(area==0)return;
    i0=(int)floorf(fminf(tx[0],fminf(tx[1],tx[2])));i1=(int)ceilf(fmaxf(tx[0],fmaxf(tx[1],tx[2])));
    j0=(int)floorf(fminf(ty[0],fminf(ty[1],ty[2])));j1=(int)ceilf(fmaxf(ty[0],fmaxf(ty[1],ty[2])));
    if(i0<0)i0=0;
    if(j0<0)j0=0;
    if(i1>H-1)i1=H-1;
    if(j1>W-1)j1=W-1;
    for(j=j0;j<=j1;j++)for(i=i0;i<=i1;i++){
        float cx=i+0.5f,cy=j+0.5f,l0,l1,l2,z;
        int px,py,p;
        if(scissor&&(i<(int)scissor[0]||i>=(int)scissor[2]||j<(int)scissor[1]||j>=(int)scissor[3]))continue;
        l0=((tx[1]-cx)*(ty[2]-cy)-(tx[2]-cx)*(ty[1]-cy))/area;
        l1=((tx[2]-cx)*(ty[0]-cy)-(tx[0]-cx)*(ty[2]-cy))/area;
        l2=1.0f-l0-l1;
        if(l0<0||l1<0||l2<0)continue;
        px=W-1-j;py=H-1-i;p=py*W+px;
        if(role==NITRO_GX3D_PRUNE_SHAPE){
            /* see-through texels, moving with the polygon */
            uint32_t h=pm_mix((uint32_t)first*7919u^(uint32_t)(px-dx)*104729u^(uint32_t)(py-dy)*1299709u);
            if((h&3u)==0)continue;
        }
        z=l0*dz[0]+l1*dz[1]+l2*dz[2];
        if(pass==0){
            if(z<sPmDepth[p]){sPmDepth[p]=z;sPmId[p]=(uint8_t)id;}
        }else if(z<sPmDepth[p]&&id!=sPmId[p]){
            sPmCount[slot][p]++;
            sPmSum[slot][p]+=pm_mix((uint32_t)first);
        }
    }
}
/* The four directions' passes for one eye, everything or pruned. */
static void pm_passes(const float rect[4],float stereo,float conv,unsigned clearId,const NitroGx3dPruneResult *res,
                      int slot)
{
    static const int dx[4]={-1,1,0,0},dy[4]={0,0,-1,1};
    int dir,z,pass;
    size_t b,t;
    for(dir=0;dir<4;dir++){
        for(t=0;t<(size_t)PM_W*PM_H;t++){sPmDepth[t]=1e30f;sPmId[t]=(uint8_t)clearId;}
        for(pass=0;pass<2;pass++){
            int sx=pass?0:dx[dir],sy=pass?0:dy[dir];
            for(b=0;b<sPm.nb;b++){
                if(sPm.role[b]==NITRO_GX3D_PRUNE_OUT)continue;
                if(!res){
                    for(t=0;t<sPm.b[b].count;t+=3)pm_draw(pass,sPm.b[b].first+t,rect,sx,sy,stereo,conv,NULL,slot);
                    continue;
                }
                {
                    const NitroGx3dPruneList *l=&sPmLists[b];
                    int whole=pass?NITRO_GX3D_PRUNE_D:NITRO_GX3D_PRUNE_A;
                    for(t=0;t<l->count[whole];t+=3)pm_draw(pass,sPmIdx[l->offset[whole]+t],rect,sx,sy,stereo,conv,NULL,slot);
                    for(z=0;z<4;z++){
                        int list=(pass?NITRO_GX3D_PRUNE_ZONE_B:NITRO_GX3D_PRUNE_ZONE_A)+z;
                        unsigned sc[4];
                        NitroPort_Gx3dPruneScissor(res->zone[z],sPmScreenW,PM_H,sc);
                        for(t=0;t<l->count[list];t+=3)pm_draw(pass,sPmIdx[l->offset[list]+t],rect,sx,sy,stereo,conv,sc,slot);
                    }
                }
            }
        }
    }
}
static int pm_compare(const float rect[4],int eyes,float stereo,float conv,unsigned clearId,int screenW,
                      NitroGx3dPruneResult *out)
{
    NitroGx3dPruneView view;
    NitroGx3dPruneResult res;
    size_t p,b;
    int eye,diff=0,ok,indices;
    float st[2]={eyes==2?-stereo:0.0f,stereo};
    sPmScreenW=screenW;
    view.x0=rect[0];view.y0=rect[1];view.x1=rect[2];view.y1=rect[3];
    view.width=screenW;view.height=PM_H;view.eyes=eyes;
    view.stereo[0]=st[0];view.stereo[1]=st[1];view.convergence=conv;view.clear_id=clearId;
    ok=NitroPort_Gx3dPruneEdges(sPm.v,sPm.b,sPm.nb,sPm.role,&view,sPmIdx,sizeof(sPmIdx)/sizeof(sPmIdx[0]),
                                sPmLists,&res);
    CHECK(ok);
    if(!ok)return -1;
    /* (the lists: whole triangles, in their batch, 8-aligned) */
    indices=1;
    for(b=0;b<sPm.nb;b++){
        int l;
        for(l=0;l<NITRO_GX3D_PRUNE_LISTS;l++){
            unsigned t;
            if(sPmLists[b].offset[l]%8u)indices=0;
            for(t=0;t<sPmLists[b].count[l];t++){
                uint16_t ix=sPmIdx[sPmLists[b].offset[l]+t];
                if(ix<sPm.b[b].first||ix>=sPm.b[b].first+sPm.b[b].count||(t%3u)!=(unsigned)((ix-sPm.b[b].first)%3u))indices=0;
            }
        }
    }
    CHECK(indices);
    for(eye=0;eye<eyes;eye++){
        memset(sPmCount,0,sizeof(sPmCount));
        memset(sPmSum,0,sizeof(sPmSum));
        pm_passes(rect,eyes==2?st[eye]:0.0f,conv,clearId,NULL,0);
        pm_passes(rect,eyes==2?st[eye]:0.0f,conv,clearId,&res,1);
        for(p=0;p<(size_t)screenW*PM_H;p++){
            if(sPmCount[0][p]!=sPmCount[1][p]||sPmSum[0][p]!=sPmSum[1][p])diff++;
            if(sPmCount[0][p])sPmMarked++;
        }
    }
    if(out)*out=res;
    return diff;
}
static void test_edge_pruning(void)
{
    static const struct { float rect[4]; int screenW,eyes; float stereo,conv; unsigned clearId; } views[]={
        {{40,0,360,240},400,1,0.0f,1.0f,63},         /* the upper screen, the slider down */
        {{40,0,360,240},400,2,0.01f,2.5f,63},        /* the slider up */
        {{40,0,360,240},400,2,0.04f,2.0f,63},        /* (more than it goes) */
        {{41.25f,0,361.25f,240},400,2,0.01f,2.5f,63},/* the screen shaking */
        {{-12.5f,0,307.5f,240},400,2,0.01f,2.5f,63}, /* past the screen's edges */
        {{92.5f,0,412.5f,240},400,1,0.0f,1.0f,0},
        {{0,0,400,240},400,2,0.01f,2.5f,63},         /* a wide view */
        {{0,0,320,240},320,1,0.0f,1.0f,63},          /* the lower screen */
        {{40,0,360,240},400,1,0.0f,1.0f,0},          /* the rear plane's ID the ground's */
    };
    size_t k;
    unsigned scene;
    unsigned pruned=0,all=0;
    for(scene=0;scene<4;scene++){
        pm_scene((int)scene,0x1234u+scene*977u);
        for(k=0;k<sizeof(views)/sizeof(views[0]);k++){
            NitroGx3dPruneResult res;
            int diff;
            memset(&res,0,sizeof(res));
            diff=pm_compare(views[k].rect,views[k].eyes,views[k].stereo,views[k].conv,views[k].clearId,
                                views[k].screenW,&res);
            if(diff){printf("edge pruning: scene %u view %u: %d pixels differ\n",scene,(unsigned)k,diff);}
            if(getenv("PM_DEBUG"))printf("scene %u view %u: %u triangles, A %u D %u zones A %u B %u, %u marked\n",scene,(unsigned)k,res.triangles,res.a,res.d,res.zone_a,res.zone_b,sPmMarked);
            sPmMarked=0;
            CHECK(diff==0);
            pruned+=res.d;all+=res.triangles;
            if(scene==1&&k<2){
                /* most of a route's ground can't get an outline */
                CHECK(res.d*5u<res.triangles);
                CHECK(res.a*2u<res.triangles);
            }
        }
    }
    printf("edge pruning: %u of %u triangles drawn in the outlines' passes\n",pruned,all);
    {
        /* no room for the lists: 0 (the passes draw every triangle then) */
        NitroGx3dPruneView view;
        memset(&view,0,sizeof(view));
        view.x0=40;view.x1=360;view.y1=240;view.width=400;view.height=240;view.eyes=1;view.convergence=1;view.clear_id=63;
        CHECK(!NitroPort_Gx3dPruneEdges(sPm.v,sPm.b,sPm.nb,sPm.role,&view,sPmIdx,6,sPmLists,NULL));
    }
    NitroPort_Gx3dPruneFree();
}
/* --- A band of rows drawn by itself (NitroPort_Gx3dBandRanges) ---
 * An H-blank effect's run of lines (the grass's slices) draws the 3D again
 * in the run's rows alone: only the triangles that reach them. The run's
 * pixels (depth and polygon ID, drawn as the GPU does: pm_draw, the run's
 * rows as the scissor) must come out the same from the parts it gives as
 * from every triangle, at the upper screen's places for the 3D, with the
 * slider up or down; 2 rows more each side, as port_gx3d_pica.c asks. */
static void band_draw(const float rect[4],float stereo,int top,int bottom,const float *lo,const float *hi,int culled,
                      unsigned *kept,int *ok)
{
    unsigned sc[4];
    size_t b,t;
    float h=(rect[3]-rect[1])*0.5f,c=(rect[1]+rect[3])*0.5f;
    float bl=((float)(top-2)-c)/h,bh=((float)(bottom+2)-c)/h;
    /* (target pixel (i, j) is the screen's (W - 1 - j, H - 1 - i): rows top
     * .. bottom - 1 are i from H - bottom to H - top) */
    sc[0]=(unsigned)(PM_H-bottom);sc[1]=0;sc[2]=(unsigned)(PM_H-top);sc[3]=(unsigned)sPmScreenW;
    for(t=0;t<(size_t)PM_W*PM_H;t++){sPmDepth[t]=1e30f;sPmId[t]=63;}
    for(b=0;b<sPm.nb;b++){
        NitroGx3dRange r[8];
        size_t n,i;
        uint32_t prev=sPm.b[b].first;
        if(!culled){
            for(t=0;t<sPm.b[b].count;t+=3)pm_draw(0,sPm.b[b].first+t,rect,0,0,stereo,2.5f,sc,0);
            continue;
        }
        n=NitroPort_Gx3dBandRanges(lo,hi,&sPm.b[b],bl,bh,r,sizeof(r)/sizeof(r[0]));
        for(i=0;i<n;i++){
            /* (in the batch, in order, whole triangles) */
            if(r[i].first<prev||r[i].first%3u||r[i].count%3u||!r[i].count||
               r[i].first+r[i].count>sPm.b[b].first+sPm.b[b].count)*ok=0;
            prev=r[i].first+r[i].count;
            for(t=0;t<r[i].count;t+=3)pm_draw(0,r[i].first+t,rect,0,0,stereo,2.5f,sc,0);
            *kept+=r[i].count/3u;
        }
    }
}
static void test_band_ranges(void)
{
    static const float rects[][4]={
        {40,0,360,240},        /* the DS's 3D on the upper screen */
        {0,0,400,240},         /* a battle's start: stretched over it */
        {-12.5f,0,307.5f,240}, /* (moved by a run's scroll, past the edge) */
        {27,0,347,240},
    };
    static const float stereos[]={0.0f,0.01f,-0.03f};
    static float lo[PM_MAXV/3],hi[PM_MAXV/3],refDepth[PM_W*PM_H];
    static uint8_t refId[PM_W*PM_H];
    unsigned scene,kept=0,all=0;
    size_t k,e,p;
    int runs,ok=1;
    sPmScreenW=PM_W;
    for(scene=0;scene<4;scene++){
        pm_scene((int)scene,0x2468u+scene*331u);
        NitroPort_Gx3dTriangleRows(sPm.v,sPm.nv/3,lo,hi);
        for(k=0;k<sizeof(rects)/sizeof(rects[0]);k++)for(e=0;e<sizeof(stereos)/sizeof(stereos[0]);e++){
            for(runs=1;runs<=96;runs=runs==1?12:runs==12?24:runs*4){
                int r;
                for(r=0;r<runs;r++){
                    int top=r*PM_H/runs,bottom=(r+1)*PM_H/runs,diff=0;
                    unsigned kb=0;
                    band_draw(rects[k],stereos[e],top,bottom,lo,hi,0,&kb,&ok);
                    memcpy(refDepth,sPmDepth,sizeof(refDepth));
                    memcpy(refId,sPmId,sizeof(refId));
                    band_draw(rects[k],stereos[e],top,bottom,lo,hi,1,&kb,&ok);
                    for(p=0;p<(size_t)PM_W*PM_H;p++)diff+=refDepth[p]!=sPmDepth[p]||refId[p]!=sPmId[p];
                    if(diff)printf("band ranges: scene %u rect %u eye %u rows %d-%d: %d pixels differ\n",scene,(unsigned)k,(unsigned)e,top,bottom,diff);
                    CHECK(diff==0);
                    kept+=kb;
                    all+=(unsigned)(sPm.nv/3);
                }
            }
        }
    }
    CHECK(ok);
    /* (24 runs of 10 rows: each run far fewer than all) */
    CHECK(kept*3u<all);
    printf("band ranges: %u of %u triangles drawn in the runs\n",kept,all);
    {
        /* a corner at w 0, behind, or not a number: in every band */
        NitroGx3dGpuVertex v[9];
        NitroGx3dBatch b;
        NitroGx3dRange r[4];
        float l[3],h[3];
        memset(v,0,sizeof(v));
        for(p=0;p<9;p++){v[p].position[1]=0.9f;v[p].position[3]=1.0f;}   /* (near the top) */
        v[1].position[3]=0.0f;
        v[5].position[3]=-2.0f;
        v[7].position[1]=NAN;
        NitroPort_Gx3dTriangleRows(v,3,l,h);
        CHECK(l[0]==-INFINITY&&h[0]==INFINITY);
        CHECK(l[1]==-INFINITY&&h[1]==INFINITY);
        CHECK(l[2]==-INFINITY&&h[2]==INFINITY);
        memset(&b,0,sizeof(b));
        b.first=0;b.count=9;
        CHECK(NitroPort_Gx3dBandRanges(l,h,&b,0.5f,0.6f,r,4)==1&&r[0].first==0&&r[0].count==9);
        /* none reaching it: nothing; an empty batch: nothing */
        for(p=0;p<9;p++){v[p].position[1]=0.9f;v[p].position[3]=1.0f;}
        NitroPort_Gx3dTriangleRows(v,3,l,h);
        CHECK(l[0]==-0.9f&&h[0]==-0.9f);
        CHECK(NitroPort_Gx3dBandRanges(l,h,&b,0.5f,0.6f,r,4)==0);
        CHECK(NitroPort_Gx3dBandRanges(l,h,&b,-0.95f,-0.85f,r,4)==1&&r[0].first==0&&r[0].count==9);
        b.count=0;
        CHECK(NitroPort_Gx3dBandRanges(l,h,&b,-1.0f,1.0f,r,4)==0);
    }
    {
        /* parts far apart, more than there's room for: the last goes on */
        static float l[64],h[64];
        NitroGx3dBatch b;
        NitroGx3dRange r[2];
        size_t n;
        for(p=0;p<64;p++){l[p]=h[p]=(p%20u)==0u?0.0f:5.0f;}   /* (triangles 0, 20, 40, 60 reach it) */
        memset(&b,0,sizeof(b));
        b.first=0;b.count=64*3;
        n=NitroPort_Gx3dBandRanges(l,h,&b,-0.1f,0.1f,r,2);
        CHECK(n==2&&r[0].first==0&&r[0].count==3&&r[1].first==20*3&&r[1].first+r[1].count==61*3);
        /* a few apart: one part */
        for(p=0;p<64;p++){l[p]=h[p]=(p%4u)==0u?0.0f:5.0f;}
        n=NitroPort_Gx3dBandRanges(l,h,&b,-0.1f,0.1f,r,2);
        CHECK(n==1&&r[0].first==0&&r[0].first+r[0].count==61*3);
        /* a batch from triangle 10 on: its own triangles' numbers */
        b.first=10*3;b.count=20*3;
        n=NitroPort_Gx3dBandRanges(l,h,&b,-0.1f,0.1f,r,2);
        CHECK(n==1&&r[0].first==12*3&&r[0].first+r[0].count==29*3);
    }
}
static void run_all(void);
/* A thread that falls behind: the game doesn't wait, the scene after the
 * one it's on is left out (nothing drawn, the last scene stays), and what
 * a left-out scene sets (here the vertex Z) still holds after it. */
static void test_thread_behind(void)
{
    const NitroGx3dScene *scene;
    uint32_t skippedBefore, skipped;
    reset_geometry();
    NitroPort_Gx3dScene();                 /* the thread has caught up */
    NitroPort_Gx3dThreadStats(NULL,NULL,&skippedBefore);
    sHold=1;                               /* and now stops */
    triangle(0,RGB(31,0,0));swap();        /* A */
    triangle(0,RGB(0,31,0));swap();        /* B: two behind, so... */
    triangle(0,RGB(0,0,31));swap();        /* C: left out */
    swap();                                /* D: left out */
    sHold=0;sem_post(&sGate);
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==1);
    if(scene->count==1)CHECK(scene->triangles[0].v[0].color==RGB(0,31,0));
    /* E, decided at D's SWAP: left out too. Its vertices' Z stays. */
    NitroPort_GxDirectWrite(0x40,0);
    vertex(-3000,-3000,2000);vertex(3000,-3000,2000);vertex(0,3000,2000);
    NitroPort_GxDirectWrite(0x41,0);
    swap();
    /* F: caught up, drawn, with E's Z under its X/Y-only vertices. */
    NitroPort_GxDirectWrite(0x20,RGB(31,31,0));
    NitroPort_GxDirectWrite(0x40,0);
    NitroPort_GxDirectWrite(0x25,word2(-3000,-3000));
    NitroPort_GxDirectWrite(0x25,word2(3000,-3000));
    NitroPort_GxDirectWrite(0x25,word2(0,3000));
    NitroPort_GxDirectWrite(0x41,0);
    swap();
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==1);
    if(scene->count==1){
        CHECK(scene->triangles[0].v[0].color==RGB(31,31,0));
        CHECK(scene->triangles[0].v[0].clip[2]==2000);
    }
    NitroPort_Gx3dThreadStats(NULL,NULL,&skipped);
    CHECK(skipped-skippedBefore==3);
}
/* A frame that won't be shown, faster than 1x (NitroPort_Gx3dLeaveOut): its
 * scene is left out with the thread caught up (nothing drawn, the last
 * scene stays), what it sets still holds after it, and the next one, wanted
 * again, is drawn. Not counted with the scenes the same as the one before. */
static void test_thread_leave_out(void)
{
    const NitroGx3dScene *scene;
    uint32_t skippedBefore, skipped, speedBefore=NitroPort_Gx3dSpeedScenesLeftOut(), sameBefore=NitroPort_Gx3dSameScenesLeftOut();
    reset_geometry();
    triangle(0,RGB(31,0,0));swap();        /* A */
    scene=NitroPort_Gx3dScene();           /* the thread has caught up */
    CHECK(scene->count==1);
    NitroPort_Gx3dThreadStats(NULL,NULL,&skippedBefore);
    CHECK(NitroPort_Gx3dLeaveOut(1)==1);
    /* B and C: left out (the thread caught up after each: not for being
     * behind). C's vertices' Z stays. */
    triangle(0,RGB(0,31,0));swap();
    NitroPort_Gx3dScene();
    NitroPort_GxDirectWrite(0x20,RGB(0,0,31));
    NitroPort_GxDirectWrite(0x40,0);
    vertex(-3000,-3000,2000);vertex(3000,-3000,2000);vertex(0,3000,2000);
    NitroPort_GxDirectWrite(0x41,0);
    swap();
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==1);
    if(scene->count==1)CHECK(scene->triangles[0].v[0].color==RGB(31,0,0));
    CHECK(NitroPort_Gx3dLeaveOut(0)==1);
    /* D: drawn, with C's Z under its X/Y-only vertices. */
    NitroPort_GxDirectWrite(0x20,RGB(31,31,0));
    NitroPort_GxDirectWrite(0x40,0);
    NitroPort_GxDirectWrite(0x25,word2(-3000,-3000));
    NitroPort_GxDirectWrite(0x25,word2(3000,-3000));
    NitroPort_GxDirectWrite(0x25,word2(0,3000));
    NitroPort_GxDirectWrite(0x41,0);
    swap();
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==1);
    if(scene->count==1){
        CHECK(scene->triangles[0].v[0].color==RGB(31,31,0));
        CHECK(scene->triangles[0].v[0].clip[2]==2000);
    }
    NitroPort_Gx3dThreadStats(NULL,NULL,&skipped);
    CHECK(skipped-skippedBefore==2);
    CHECK(NitroPort_Gx3dSpeedScenesLeftOut()-speedBefore==2);
    CHECK(NitroPort_Gx3dSameScenesLeftOut()==sameBefore);
    /* Turned off in the middle of a scene with vertices left out already
     * (E): off from its SWAP_BUFFERS on, the whole of E left out (not
     * published with only its second triangle), D still on the screen;
     * F drawn. Off again before any vertex: at once. */
    CHECK(NitroPort_Gx3dLeaveOut(1)==1);
    triangle(0,RGB(0,31,31));
    CHECK(NitroPort_Gx3dLeaveOut(0)==0);
    triangle(0,RGB(31,0,31));swap();
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==1);
    if(scene->count==1)CHECK(scene->triangles[0].v[0].color==RGB(31,31,0));
    CHECK(NitroPort_Gx3dLeaveOut(0)==1);
    triangle(0,RGB(31,31,31));swap();
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==1);
    if(scene->count==1)CHECK(scene->triangles[0].v[0].color==RGB(31,31,31));
    CHECK(NitroPort_Gx3dSpeedScenesLeftOut()-speedBefore==3);
    CHECK(NitroPort_Gx3dLeaveOut(1)==1);
    CHECK(NitroPort_Gx3dLeaveOut(0)==1);
    triangle(0,RGB(0,0,31));swap();
    scene=NitroPort_Gx3dScene();
    if(scene->count==1)CHECK(scene->triangles[0].v[0].color==RGB(0,0,31));
    CHECK(NitroPort_Gx3dSpeedScenesLeftOut()-speedBefore==3);
}
/* A battle's start in the field (NitroPort_FieldEffect): a scene the same
 * as the one before, word for word, has the next left out (the field
 * stands still: its 3D made again and again on the core that draws the
 * effect). Moving after all, it's on the screen a scene late. Not outside
 * one: identical scenes are all drawn. */
static void test_same_scenes_left_out(void)
{
    const NitroGx3dScene *scene;
    uint32_t same0, skipped0, skipped;
    reset_geometry();
    NitroPort_Gx3dScene();
    NitroPort_Gx3dThreadStats(NULL,NULL,&skipped0);
    same0=NitroPort_Gx3dSameScenesLeftOut();
    NitroPort_Gx3dSetInterpolation(1);     /* (for E's in-between scene below) */
    triangle(0,RGB(31,0,0));swap();NitroPort_Gx3dScene();
    triangle(0,RGB(31,0,0));swap();NitroPort_Gx3dScene();
    triangle(0,RGB(31,0,0));swap();NitroPort_Gx3dScene();
    CHECK(NitroPort_Gx3dSameScenesLeftOut()==same0);
    NitroPort_SetFieldEffect(1);
    triangle(0,RGB(31,0,0));swap();NitroPort_Gx3dScene();   /* A (looked at from its end) */
    triangle(0,RGB(31,0,0));swap();NitroPort_Gx3dScene();   /* B */
    triangle(0,RGB(31,0,0));swap();NitroPort_Gx3dScene();   /* C, the same as B: D left out */
    CHECK(NitroPort_Gx3dSameScenesLeftOut()==same0+1u);
    triangle(0,RGB(0,31,0));swap();                        /* D: moved after all */
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==1);
    if(scene->count==1)CHECK(scene->triangles[0].v[0].color==RGB(31,0,0));   /* (C's still) */
    {
        /* C stands for D's frame too (NitroPort_Gx3dSameAs): D's SWAP_BUFFERS
         * count, the next after C's; for no other scene */
        uint32_t st=0,sq=0;
        CHECK(NitroPort_Gx3dSameAs(scene->serial,&st,&sq)==1);
        CHECK(sq==scene->swap_seq+1u);
        CHECK(NitroPort_Gx3dSameAs(scene->serial+1u,&st,&sq)==0);
    }
    triangle(0,RGB(31,31,0));swap();                       /* E: drawn (D wasn't C) */
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==1);
    if(scene->count==1)CHECK(scene->triangles[0].v[0].color==RGB(31,31,0));
    CHECK(NitroPort_Gx3dSameAs(scene->serial,NULL,NULL)==0);   /* (E: left out after it, none) */
    /* (E's in-between scene from D's frame, the last C stood for) */
    {
        const NitroGx3dScene *m=NitroPort_Gx3dMidOf(scene);
        CHECK(m!=NULL);
        if(m)CHECK(m->swap_seq_before==scene->swap_seq-1u);
    }
    NitroPort_Gx3dSetInterpolation(0);
    CHECK(NitroPort_Gx3dSameScenesLeftOut()==same0+1u);
    NitroPort_SetFieldEffect(0);
    triangle(0,RGB(31,31,0));swap();NitroPort_Gx3dScene(); /* F (still looked at), the same as E: G left out */
    triangle(0,RGB(31,31,0));swap();NitroPort_Gx3dScene(); /* G */
    triangle(0,RGB(31,31,0));swap();NitroPort_Gx3dScene(); /* H, the same as G: drawn (no effect now) */
    triangle(0,RGB(0,0,31));swap();
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==1);
    if(scene->count==1)CHECK(scene->triangles[0].v[0].color==RGB(0,0,31));
    NitroPort_Gx3dThreadStats(NULL,NULL,&skipped);
    CHECK(skipped-skipped0==NitroPort_Gx3dSameScenesLeftOut()-same0);
    CHECK(NitroPort_Gx3dSameScenesLeftOut()==same0+2u);
}
/* A shape's display list cut to a slab of its coordinates
 * (NitroPort_Gx3dTrimList: Route 206's river mirrored past the scenery,
 * the strip of the map that can be seen): cut to the view's width, the
 * scene is the one the whole list makes. And with the sun shadows on, the
 * geometry thread doesn't pass over lists out of the view that they keep. */
static unsigned dl_pack(uint32_t *out,const uint32_t *cmds,unsigned nwords)
{
    static const unsigned params[256]={
        [0x11]=0,[0x12]=1,[0x1C]=3,[0x20]=1,[0x21]=1,[0x22]=1,[0x23]=2,[0x25]=1,
        [0x28]=1,[0x40]=1,[0x41]=0,
    };
    unsigned n=0,header=0,slots=4,i=0;
    while(i<nwords){
        unsigned op=cmds[i++],k;
        if(slots==4){header=n++;out[header]=0;slots=0;}
        out[header]|=op<<(slots++*8);
        for(k=0;k<params[op];k++)out[n++]=cmds[i++];
    }
    return n;
}
#define LIST_MAX 64u
typedef struct ListScene {
    unsigned count, shadows;
    NitroGx3dTriangle tris[LIST_MAX], shadow[LIST_MAX];
} ListScene;
static void list_scene(const uint32_t *w,unsigned n,ListScene *out)
{
    const NitroGx3dScene *scene;
    reset_geometry();
    swap();
    NitroPort_Gx3dScene();
    NitroPort_GxDirectWrite(0x29,1u|(3u<<6)|(31u<<16));   /* light 0, both sides */
    NitroPort_GxDirectWrite(0x30,RGB(31,0,0));              /* diffuse red */
    NitroPort_GxDirectWrite(0x33,RGB(31,31,31));
    NitroPort_GxDirectWrite(0x32,511u<<20);
    NitroPort_GxFifoWords(w,n);
    swap();
    scene=NitroPort_Gx3dScene();
    out->count=scene->count<LIST_MAX?scene->count:LIST_MAX;
    out->shadows=scene->shadow_count<LIST_MAX?scene->shadow_count:LIST_MAX;
    memcpy(out->tris,scene->triangles,sizeof(out->tris[0])*out->count);
    if(out->shadows)memcpy(out->shadow,scene->shadow_triangles,sizeof(out->shadow[0])*out->shadows);
}
static int same_triangles(const NitroGx3dTriangle *a,const NitroGx3dTriangle *b,unsigned count)
{
    unsigned i,k;
    for(i=0;i<count;i++){
        if(a[i].polygon_attr!=b[i].polygon_attr)return 0;
        for(k=0;k<3;k++){
            const NitroGx3dVertex *x=&a[i].v[k],*y=&b[i].v[k];
            if(memcmp(x->clip,y->clip,sizeof(x->clip)) || x->x!=y->x || x->y!=y->y ||
               x->depth!=y->depth || x->s!=y->s || x->t!=y->t || x->color!=y->color)return 0;
        }
    }
    return 1;
}
static unsigned list_quad(uint32_t *c,int x,int z)
{
    unsigned n=0;
    c[n++]=0x23;c[n++]=word2((int16_t)x,-3000);c[n++]=(uint16_t)z;
    c[n++]=0x25;c[n++]=word2((int16_t)(x+3000),-3000);
    c[n++]=0x25;c[n++]=word2((int16_t)(x+3000),3000);
    c[n++]=0x28;c[n++]=(uint32_t)(1u<<20);                  /* (VTX_DIFF: z + 1) */
    return n;
}
/* The land's trees (NitroPort_Gx3dTreeLists): a tree shape's list as its
 * canopies and its stumps apart, drawing what the list draws; each tree's
 * layers laid on the ground from its own stump for a sun, across the
 * light's way and along it, facing up as the tree faces the camera; a
 * row's tops on the stumps of another list, a tree each 32 units. And the
 * marks that only say how polygons are drawn: on their triangles, nothing
 * kept whole or reached for. */
static unsigned tree_quad(uint32_t *c,int x0,int x1,int y0,int y1,int z0,int z1,int s0,int t0)
{
    /* (bottom left, bottom right, top right, top left; a texel a 64th) */
    const int xs[4]={x0,x1,x1,x0},ys[4]={y0,y0,y1,y1},zs[4]={z0,z0,z1,z1};
    unsigned n=0,k;
    for(k=0;k<4;k++){
        int s=s0+(xs[k]-x0)/4,t=t0-(k>=2?(y1!=y0?(y1-y0)/4:(z0-z1)/4):0);
        c[n++]=0x22;c[n++]=word2((int16_t)s,(int16_t)t);
        c[n++]=0x23;c[n++]=word2((int16_t)xs[k],(int16_t)ys[k]);c[n++]=(uint16_t)zs[k];
    }
    return n;
}
#define TREE_RED(v) ((unsigned)((v)->color&31u))
typedef struct TreeCorner { int32_t x,y,z; float s,t; unsigned r,g,b; } TreeCorner;
/* (seen from above and behind, as the field's camera sees the land: the
 * screen's up is the world's up and away; what stands and what lies flat
 * both seen) */
static const int32_t sTreeView[16]={ONE,0,0,0, 0,2349,839,0, 0,-3355,587,0, 0,0,0,ONE};
static void tree_view(void)
{
    unsigned k;
    reset_geometry();
    NitroPort_GxDirectWrite(0x10,0);
    for(k=0;k<16;k++)NitroPort_GxDirectWrite(0x16,(uint32_t)sTreeView[k]);
    NitroPort_GxDirectWrite(0x10,2);
    swap_done();
}
/* (the same view of what's dx to the right) */
static void tree_view_at(int32_t dx)
{
    unsigned k;
    reset_geometry();
    NitroPort_GxDirectWrite(0x10,0);
    for(k=0;k<16;k++)NitroPort_GxDirectWrite(0x16,(uint32_t)(k==12?dx:sTreeView[k]));
    NitroPort_GxDirectWrite(0x10,2);
    swap_done();
}
/* (a list's triangles' corners, sent with the polygon attributes given
 * under that view: back in the list's own coordinates, a few units off
 * at most) */
static unsigned tree_scene(const void *list,uint32_t bytes,uint32_t attr,TreeCorner *out,unsigned max)
{
    const NitroGx3dScene *scene;
    const double a=2349.0/4096.0,b=-3355.0/4096.0,c2=839.0/4096.0,d=587.0/4096.0,det=a*d-b*c2;
    unsigned n=0,i,k;
    NitroPort_GxDirectWrite(0x29,attr);
    if(list && bytes)NitroPort_GxFifoWords(list,bytes/4u);
    swap();
    scene=NitroPort_Gx3dScene();
    for(i=0;i<scene->count;i++){
        for(k=0;k<3 && n<max;k++,n++){
            const NitroGx3dVertex *v=&scene->triangles[i].v[k];
            /* (clip y = a y + b z, clip z = c y + d z) */
            out[n].x=v->clip[0];
            out[n].y=(int32_t)floor((d*v->clip[1]-b*v->clip[2])/det+0.5);
            out[n].z=(int32_t)floor((a*v->clip[2]-c2*v->clip[1])/det+0.5);
            out[n].s=v->s;out[n].t=v->t;
            out[n].r=TREE_RED(v);out[n].g=(unsigned)((v->color>>5)&31u);out[n].b=(unsigned)((v->color>>10)&31u);
        }
    }
    return n;
}
/* (a corner there, and its red in 31sts, or -1) */
static int tree_red(const TreeCorner *c,unsigned n,int x,int y,int z)
{
    unsigned i;
    for(i=0;i<n;i++)if(abs(c[i].x-x)<=1 && abs(c[i].y-y)<=8 && abs(c[i].z-z)<=8)return (int)c[i].r;
    return -1;
}
/* (a corner there with those texture coordinates, in texels) */
static int tree_st(const TreeCorner *c,unsigned n,int x,int y,int z,float s,float t)
{
    unsigned i;
    for(i=0;i<n;i++)
        if(abs(c[i].x-x)<=1 && abs(c[i].y-y)<=8 && abs(c[i].z-z)<=8 && fabsf(c[i].s-s)<0.1f && fabsf(c[i].t-t)<0.1f)return 1;
    return 0;
}
/* (a corner there with that red, green and blue) */
static int tree_rgb(const TreeCorner *c,unsigned n,int x,int y,int z,unsigned r,unsigned g,unsigned b)
{
    unsigned i;
    for(i=0;i<n;i++)
        if(abs(c[i].x-x)<=1 && abs(c[i].y-y)<=8 && abs(c[i].z-z)<=8 && c[i].r==r && c[i].g==g && c[i].b==b)return 1;
    return 0;
}
static int tree_has(const TreeCorner *c,unsigned n,int x,int y,int z)
{
    unsigned i;
    for(i=0;i<n;i++)if(abs(c[i].x-x)<=1 && abs(c[i].y-y)<=8 && abs(c[i].z-z)<=8)return 1;
    return 0;
}
/* (a building's walls' shade: test_wall_tint) */
static void test_wall_tint(void);
static void test_shadow_hull(void);
/* A building's shadow on ground of more than one height
 * (NitroPort_Gx3dShadowPieces): each height's outline on its own cells
 * alone, the pieces together the whole of it, none past its cells; the
 * same grid and outline give the same lists (nothing of the camera's in
 * them); its soft edge cut the same. */
static uint32_t pieces_area2(const uint32_t *w,uint32_t n,int32_t y,int32_t xlo,int32_t xhi,int *inside,int *atY)
{
    uint32_t i=0;
    int64_t area=0;
    int32_t v[64][2];
    unsigned m=0,k;
    *inside=1;*atY=1;
    while(i<n){
        uint32_t c=w[i++];
        if(c==0x20u)i++;
        else if(c==0x40u){i++;m=0;}
        else if(c==0x23u){
            int32_t x=(int16_t)(w[i]&0xFFFFu),yy=(int16_t)(w[i]>>16),z=(int16_t)(w[i+1]&0xFFFFu);
            i+=2;
            if(m<64){v[m][0]=x;v[m][1]=z;m++;}
            if(x<xlo || x>xhi)*inside=0;
            if(yy!=y)*atY=0;
        }else if(c==0x41u){
            /* (a strip: each triangle's area, twice) */
            for(k=2;k<m;k++){
                int64_t a=(int64_t)(v[k-1][0]-v[k-2][0])*(v[k][1]-v[k-2][1])-(int64_t)(v[k-1][1]-v[k-2][1])*(v[k][0]-v[k-2][0]);
                area+=a<0?-a:a;
            }
        }else return 0;
    }
    return (uint32_t)area;
}
static void test_shadow_pieces(void)
{
    /* an outline 4000 x 2000 (a quarter: 1000 x 500), over a grid of 5 x 3
     * cells 1000 a side from -500, -500: the two columns on the right
     * (from x 1500) lower ground, number 1; one cell of no ground */
    static const int32_t outline[4][3]={{0,0,0},{4000,0,0},{4000,2000,0},{0,2000,0}};
    static uint32_t core[2][512],edge[2][2048],again[512],againEdge[2048];
    uint8_t cells[15];
    uint32_t cw[2]={0,0},ew[2]={0,0},aw=0,ae=0,i;
    int inside,atY;
    int32_t n0,n1;
    for(i=0;i<15;i++)cells[i]=(uint8_t)((i%5u)>=2u?1u:0u);
    n0=NitroPort_Gx3dShadowPieces(outline,4,7,12,cells,5,3,0,-500,-500,1000,core[0],512,&cw[0],edge[0],2048,&ew[0]);
    n1=NitroPort_Gx3dShadowPieces(outline,4,-33,12,cells,5,3,1,-500,-500,1000,core[1],512,&cw[1],edge[1],2048,&ew[1]);
    CHECK(n0==1 && n1==1 && cw[0] && cw[1] && ew[0] && ew[1]);
    /* (the first: x 0 to 1500, a quarter 0 to 375; the second 375 to 1000:
     * together the whole, 1000 x 500, counted twice: 1,000,000) */
    CHECK(pieces_area2(core[0],cw[0],7,0,375,&inside,&atY)==375000u && inside && atY);
    CHECK(pieces_area2(core[1],cw[1],-33,375,1000,&inside,&atY)==625000u && inside && atY);
    /* (the soft edge: no further than the cells either, 12 out at most) */
    pieces_area2(edge[0],ew[0],7,-12,375,&inside,&atY);
    CHECK(inside && atY);
    pieces_area2(edge[1],ew[1],-33,375,1012,&inside,&atY);
    CHECK(inside && atY);
    /* (the same again: the same words) */
    CHECK(NitroPort_Gx3dShadowPieces(outline,4,7,12,cells,5,3,0,-500,-500,1000,again,512,&aw,againEdge,2048,&ae)==1 &&
          aw==cw[0] && !memcmp(again,core[0],aw*4u) && ae==ew[0] && !memcmp(againEdge,edge[0],ae*4u));
    /* (a cell of no ground, 0xFF: nothing there, two rectangles of the
     * rest; no room: -1, nothing past it) */
    cells[7]=0xFFu;
    aw=0;ae=0;
    CHECK(NitroPort_Gx3dShadowPieces(outline,4,-33,12,cells,5,3,1,-500,-500,1000,again,512,&aw,againEdge,2048,&ae)>=2);
    CHECK(pieces_area2(again,aw,-33,375,1000,&inside,&atY)==625000u-125000u && inside);
    aw=0;ae=0;
    CHECK(NitroPort_Gx3dShadowPieces(outline,4,7,12,cells,5,3,0,-500,-500,1000,again,8,&aw,againEdge,2048,&ae)==-1 && aw==0);
}
static void test_tree_lists(void)
{
    static uint32_t cmds[600],trees[600],tops[100],bottoms[100],whole[900];
    static TreeCorner raw[400],cut[400],sh[400],gr[100];
    const void *ground;
    uint32_t ng=0;
    unsigned gn;
    const void *lists[3];
    uint32_t bytes[3],nb=0,ns=0,nt=0,nsh=0,nsh2=0;
    const uint32_t both=(3u<<6)|(31u<<16);
    const void *canopy,*stumps,*tail,*shadow,*again;
    NitroGx3dTreeLists *t;
    unsigned c=0,i,k,nraw,ncut,n,front=0,back=0;
    /* two trees 32 units apart (a unit 64): three layers leaning back
     * and a stump flat on the ground (58 up) each */
    cmds[c++]=0x40;cmds[c++]=1;
    cmds[c++]=0x20;cmds[c++]=RGB(0,31,0);
    for(i=0;i<2;i++){
        int x=-2048+2048*(int)i;
        c+=tree_quad(&cmds[c],x-704,x+704,1843,2650,128,-1024,0,1024);
        c+=tree_quad(&cmds[c],x-1056,x+1056,1120,2220,464,-1100,0,480);
        c+=tree_quad(&cmds[c],x-1280,x+1280,406,1654,630,-1146,352,1024);
        c+=tree_quad(&cmds[c],x-1024,x+1024,58,58,960,-960,544,448);
    }
    cmds[c++]=0x41;
    bytes[0]=dl_pack(trees,cmds,c)*4u;
    /* a row's tops (two trees wide), and in another list its bottoms and
     * their stumps */
    c=0;
    cmds[c++]=0x40;cmds[c++]=1;
    c+=tree_quad(&cmds[c],-2048,2048,1200,2400,400,-800,0,992);
    cmds[c++]=0x41;
    bytes[1]=dl_pack(tops,cmds,c)*4u;
    c=0;
    cmds[c++]=0x40;cmds[c++]=1;
    c+=tree_quad(&cmds[c],-2048,2048,300,1500,500,-700,0,576);
    c+=tree_quad(&cmds[c],-2048,2048,58,58,900,-900,0,992);
    cmds[c++]=0x41;
    bytes[2]=dl_pack(bottoms,cmds,c)*4u;
    lists[0]=trees;lists[1]=tops;lists[2]=bottoms;
    CHECK(NitroPort_Gx3dTreeLists(lists,bytes,3,0)==NULL && NitroPort_Gx3dTreeLists(NULL,bytes,3,64<<12)==NULL);
    t=NitroPort_Gx3dTreeLists(lists,bytes,3,64<<12);
    CHECK(t!=NULL);
    if(!t)return;
    CHECK(NitroPort_Gx3dTreeCount(t,0)==2 && NitroPort_Gx3dTreeCount(t,1)==2 && NitroPort_Gx3dTreeCount(t,2)==2 &&
          NitroPort_Gx3dTreeCount(t,3)==0);
    /* the trees' list as its canopies, its stumps and what it leaves set:
     * sent one after another, every triangle the list draws (the stumps'
     * after the canopies') */
    canopy=NitroPort_Gx3dTreeCanopies(t,0,&nb);
    stumps=NitroPort_Gx3dTreeStumps(t,0,&ns);
    tail=NitroPort_Gx3dTreeTail(t,0,&nt);
    CHECK(canopy && stumps && tail && nb && ns && nt && !(nb&3u) && !(ns&3u) && !(nt&3u));
    tree_view();
    nraw=tree_scene(trees,bytes[0],both,raw,400);
    CHECK(nraw==48);
    if(canopy && stumps && tail && nb+ns+nt<=sizeof(whole)){
        static const unsigned from[8]={0,1,2,4,5,6,3,7};   /* (the list's quads, in the order they come now) */
        int same=1;
        memcpy(whole,canopy,nb);
        memcpy((uint8_t *)whole+nb,stumps,ns);
        memcpy((uint8_t *)whole+nb+ns,tail,nt);
        tree_view();
        ncut=tree_scene(whole,nb+ns+nt,both,cut,400);
        CHECK(ncut==48);
        for(i=0;i<8 && ncut==48 && nraw==48;i++)
            if(memcmp(&cut[i*6u],&raw[from[i]*6u],6u*sizeof(raw[0])))same=0;
        CHECK(same);
        /* (the stumps alone: the two flat quads) */
        tree_view();
        n=tree_scene(stumps,ns,both,cut,400);
        CHECK(n==12);
        for(i=0;i<n;i++)CHECK(abs(cut[i].y-58)<=8);
    }
    /* a list with no flat polygon: drawn as it is (no canopies or stumps
     * of its own), its tail and its shadows all the same */
    CHECK(!NitroPort_Gx3dTreeCanopies(t,1,&nb) && !nb && !NitroPort_Gx3dTreeStumps(t,1,&ns) && !ns);
    CHECK(NitroPort_Gx3dTreeTail(t,1,&nt) && nt);
    CHECK(NitroPort_Gx3dTreeCanopies(t,2,&nb) && NitroPort_Gx3dTreeStumps(t,2,&ns));
    CHECK(!NitroPort_Gx3dTreeCanopies(t,3,&nb) && !NitroPort_Gx3dTreeShadows(t,3,0,4096,4096,&nb));

    /* The shadows: each tree's own layers laid on the ground with their
     * texture coordinates (the renderer draws them with a softened copy
     * of the texture's outline), red 31, a unit above the ground. The
     * light going towards the camera (+z), the sun's shadows half as long
     * as what casts them is tall: a tree's as long as it is (no shorter).
     * A layer's corner: as far across as it is from the tree's middle,
     * as far along as it is above the tree's lowest leaves as the camera
     * sees them (its height and how far back it leans, TREE_SEEN_BACK,
     * half of it: "the shadow doesnt look like the tree" by the height
     * alone), from the trunk ("like if it was floting" where it began
     * where the lowest leaves' falls): the lowest layer, leaning back,
     * 0 to 1893; texels as the layer's own (22 to 62 across, 64 at its
     * foot to 44.5 at its top). No pools, no floors: no ground list. */
    shadow=NitroPort_Gx3dTreeShadows(t,0,0,4096,2048,&nsh);
    CHECK(shadow && nsh && !(nsh&3u) && !NitroPort_Gx3dTreeGround(t,0,&ng) && !ng);
    tree_view();
    n=tree_scene(shadow,nsh,both,sh,400);
    CHECK(n==36);
    for(i=0;i<2;i++){
        int x=-2048+2048*(int)i;
        CHECK(tree_st(sh,n,x-1280,122,0,22.0f,64.0f) && tree_st(sh,n,x+1280,122,0,62.0f,64.0f) &&
              tree_st(sh,n,x+1280,122,1893,62.0f,44.5f) && tree_st(sh,n,x-1280,122,1893,22.0f,44.5f));
        CHECK(tree_st(sh,n,x-1056,122,476,0.0f,30.0f) && tree_st(sh,n,x+704,122,2304,22.0f,51.44f));
        CHECK(tree_rgb(sh,n,x-1280,122,0,31,0,0));
    }
    /* the same sun: the same list, not made again */
    again=NitroPort_Gx3dTreeShadows(t,0,0,4096,2048,&nsh2);
    CHECK(again==shadow && nsh2==nsh);
    /* (the sun's as long: the tree's half as long again) */
    shadow=NitroPort_Gx3dTreeShadows(t,0,0,4096,4096,&nsh);
    tree_view();
    n=tree_scene(shadow,nsh,both,sh,400);
    CHECK(tree_has(sh,n,-2048-1280,122,0) && !tree_has(sh,n,-2048-1280,122,1893) &&
          tree_has(sh,n,-2048-1280,122,2840));
    /* the light to the right: turned with it (the tree's left towards the
     * camera) */
    shadow=NitroPort_Gx3dTreeShadows(t,0,4096,0,2048,&nsh);
    CHECK(shadow && nsh);
    tree_view();
    n=tree_scene(shadow,nsh,both,sh,400);
    CHECK(n==36);
    CHECK(tree_st(sh,n,-2048,122,1280,22.0f,64.0f) && tree_st(sh,n,-2048+1893,122,-1280,62.0f,44.5f));

    /* Their trunks' (NitroPort_Gx3dTreeTrunks, after the layers'): a quad
     * a tree from 2 units behind the trunk's middle to 6 into where its
     * lowest layer's shadow begins (at the trunk: 384), 3 units either side;
     * green across, blue 16 at the trunk and 31 at the far end, red 16. */
    {
        const void *trunks;
        uint32_t ntr=0;
        shadow=NitroPort_Gx3dTreeShadows(t,0,0,4096,2048,&nsh);
        trunks=NitroPort_Gx3dTreeTrunks(t,0,&ntr);
        CHECK(trunks && ntr && !(ntr&3u) && (const uint8_t *)trunks>=(const uint8_t *)shadow+nsh);
        tree_view();
        n=tree_scene(trunks,ntr,both,sh,400);
        CHECK(n==12);
        for(i=0;i<2;i++){
            int x=-2048+2048*(int)i;
            CHECK(tree_rgb(sh,n,x-192,122,-128,16,0,16) && tree_rgb(sh,n,x+192,122,-128,16,31,16) &&
                  tree_rgb(sh,n,x+192,122,384,16,31,31) && tree_rgb(sh,n,x-192,122,384,16,0,31));
        }
        CHECK(!NitroPort_Gx3dTreeTrunks(t,3,&ntr) && !ntr && !NitroPort_Gx3dTreeTrunks(NULL,0,&ntr));
    }

    /* a row: a tree each 32 units, each from the stump under it (another
     * list's), from its lowest leaves, the bottoms' (in another list), as
     * the camera sees them: its tops' 520 to 1978, its bottoms' 0 to 1456;
     * the bottoms'
     * trunks, not the tops' alone (17.8 units up) */
    shadow=NitroPort_Gx3dTreeShadows(t,1,0,4096,2048,&nsh);
    CHECK(shadow && nsh);
    tree_view();
    n=tree_scene(shadow,nsh,both,sh,400);
    CHECK(n==12);
    CHECK(tree_has(sh,n,-2048,122,520) && tree_has(sh,n,0,122,1978) && tree_has(sh,n,2048,122,520) &&
          tree_has(sh,n,2048,122,1978));
    CHECK(!NitroPort_Gx3dTreeTrunks(t,1,&nb) && !nb);
    shadow=NitroPort_Gx3dTreeShadows(t,2,0,4096,2048,&nsh);
    CHECK(shadow && nsh);
    tree_view();
    n=tree_scene(shadow,nsh,both,sh,400);
    CHECK(n==12 && tree_has(sh,n,-2048,122,0) && tree_has(sh,n,2048,122,1456));
    CHECK(NitroPort_Gx3dTreeTrunks(t,2,&nb) && nb);

    /* the layers with their far side shaded: none for a list with COLOR
     * commands of its own; else the list's standing polygons again, a
     * COLOR before each vertex: the light towards the camera, white at a
     * layer's top (21 of 31: half of what it's times, the sunlit side's
     * 1.35) and 6 at its foot. As colours they're
     * that; under NITRO_GX3D_TAG_CANOPY the lit colour (here the
     * material's own light, 16 of 31) times it: 3 and 11. */
    {
        const void *lit;
        uint32_t nl=0,emission=(16u|(16u<<5)|(16u<<10))<<16;
        unsigned plainN,litN;
        CHECK(!NitroPort_Gx3dTreeCanopiesLit(t,0,0,4096,&nl) && !nl && !NitroPort_Gx3dTreeCanopiesLit(t,3,0,4096,&nl));
        lit=NitroPort_Gx3dTreeCanopiesLit(t,1,0,4096,&nl);
        CHECK(lit && nl && !(nl&3u) && NitroPort_Gx3dTreeCanopiesLit(t,1,0,4096,&nsh2)==lit && nsh2==nl);
        tree_view();
        plainN=tree_scene(tops,bytes[1],both,cut,400);
        tree_view();
        litN=tree_scene(lit,nl,both,sh,400);
        /* (a row's polygon a tree at a time: two; how dark by the height
         * above the ground, 17.8 and 36.6 units of 42, one even slope:
         * 16 and 19 of 31, the light towards the camera) */
        CHECK(plainN==6 && litN==12);
        CHECK(tree_has(sh,litN,-2048,1200,400) && tree_has(sh,litN,0,2400,-800) && tree_has(sh,litN,2048,2400,-800));
        k=(unsigned)tree_red(sh,litN,-2048,1200,400);i=(unsigned)tree_red(sh,litN,2048,2400,-800);
        CHECK(k>=15u && k<=17u && i>=18u && i<=20u && i>k);
        NitroPort_SetGroundShadows(1);
        tree_view();
        NitroPort_GxDirectWrite(0x31,emission);
        NitroPort_Gx3dTag(NITRO_GX3D_TAG_CANOPY);
        litN=tree_scene(lit,nl,both&~15u,sh,400);
        NitroPort_Gx3dTag(0);
        k=(unsigned)tree_red(sh,litN,-2048,1200,400);i=(unsigned)tree_red(sh,litN,2048,2400,-800);
        CHECK(litN==12 && k>=7u && k<=9u && i>=9u && i<=11u && i>k);
        NitroPort_SetGroundShadows(0);
        /* (a light to the right: a tree's right corners darker than its
         * left, its far side; a row's, a tree at a time, the same: one
         * even slope across it, no more than 8 of 31 from side to side at
         * one height: no half of a tree dark beside its neighbour's lit
         * one, 2026-11-12) */
        lit=NitroPort_Gx3dTreeCanopiesLit(t,2,4096,0,&nl);
        CHECK(lit && nl);
        tree_view();
        litN=tree_scene(lit,nl,both,sh,400);
        CHECK(litN==12 && tree_red(sh,litN,-2048,300,500)>tree_red(sh,litN,2048,300,500) && tree_red(sh,litN,-2048,300,500)-tree_red(sh,litN,2048,300,500)<=8 && tree_red(sh,litN,2048,300,500)>=8);
    }
    /* A forest, lit by NORMALs: every tree's layers the same, whichever
     * stands between it and the sun. Four trees in a square 32 units
     * a side, the light to the right and towards the camera: the back
     * left one's shadow falls behind the front right one, middle and tip:
     * not sent; the other three's are. The light the other way: the back
     * right one's. */
    {
        static uint32_t forest[900];
        const void *one[1],*lit;
        uint32_t fb[1],nl=0;
        NitroGx3dTreeLists *f;
        c=0;
        cmds[c++]=0x40;cmds[c++]=1;
        cmds[c++]=0x21;cmds[c++]=0x1FF<<10;
        for(i=0;i<4;i++){
            int dz=2048*(int)(i>>1),x=2048*(int)(i&1);
            c+=tree_quad(&cmds[c],x-704,x+704,1843,2650,128+dz,-1024+dz,0,1024);
            c+=tree_quad(&cmds[c],x-1056,x+1056,1120,2220,464+dz,-1100+dz,0,480);
            c+=tree_quad(&cmds[c],x-1280,x+1280,406,1654,630+dz,-1146+dz,352,1024);
            c+=tree_quad(&cmds[c],x-1024,x+1024,58,58,960+dz,-960+dz,544,448);
        }
        cmds[c++]=0x41;
        fb[0]=dl_pack(forest,cmds,c)*4u;
        one[0]=forest;
        f=NitroPort_Gx3dTreeLists(one,fb,1,64<<12);
        CHECK(f!=NULL && NitroPort_Gx3dTreeCount(f,0)==4);
        if(f){
            /* (the light towards the camera: every tree's foot the same,
             * whichever stands between it and the sun, darker than its
             * top, and its two sides the same; the light to the right: a
             * tree's left foot lighter than its right, and its top's far
             * corner no darker than its foot's near one) */
            lit=NitroPort_Gx3dTreeCanopiesLit(f,0,0,4096,&nl);
            CHECK(lit && nl);
            tree_view();
            n=tree_scene(lit,nl,both,sh,400);
            CHECK(n==72 && tree_red(sh,n,-1280,406,630)>=10 && tree_red(sh,n,-1280,406,630)<tree_red(sh,n,-704,2650,-1024) &&
                  tree_red(sh,n,2048-1280,406,630)==tree_red(sh,n,-1280,406,630) &&
                  tree_red(sh,n,-1280,406,630+2048)==tree_red(sh,n,-1280,406,630) &&
                  tree_red(sh,n,-1280,406,630)==tree_red(sh,n,1280,406,630) &&
                  tree_red(sh,n,-704,2650,-1024)==tree_red(sh,n,704,2650,-1024));
            lit=NitroPort_Gx3dTreeCanopiesLit(f,0,4096,0,&nl);
            tree_view();
            n=tree_scene(lit,nl,both,sh,400);
            CHECK(n==72 && tree_red(sh,n,-1280,406,630)>tree_red(sh,n,1280,406,630) && tree_red(sh,n,1280,406,630)>=8 &&
                  tree_red(sh,n,-704,2650,-1024)>tree_red(sh,n,704,2650,-1024) &&
                  tree_red(sh,n,704,2650,-1024)>=tree_red(sh,n,-1280,406,630));
            shadow=NitroPort_Gx3dTreeShadows(f,0,3547,2048,2048,&nsh);
            CHECK(shadow && nsh);
            tree_view();
            n=tree_scene(shadow,nsh,both,sh,400);
            /* (the lowest layer's left corner at its foot, at the trunk:
             * 0.5 x -1280 to the right, 0.866 x 1280 towards the camera) */
            CHECK(tree_has(sh,n,2048-640,122,1108));
            CHECK(!tree_has(sh,n,-640,122,1108));
            shadow=NitroPort_Gx3dTreeShadows(f,0,-3547,2048,2048,&nsh);
            tree_view();
            n=tree_scene(shadow,nsh,both,sh,400);
            CHECK(tree_has(sh,n,-640,122,-1108));
            CHECK(!tree_has(sh,n,2048-640,122,-1108));
            NitroPort_Gx3dFreeTreeLists(f);
        }
    }
    /* A row's trees at its open ends (2026-11-12, "the trees are looking
     * cut"): a tree standing alone in another list of the model drawn
     * there in their place, its crown round; the row's own not drawn. A
     * lone tree at x 0, and 64 units behind it a row two trees wide, its
     * foot and its stumps as the lone tree's: both its trees are at an
     * end. */
    {
        static uint32_t lone[300],row[300];
        const void *two[2],*lit;
        uint32_t tb[2],nl=0;
        NitroGx3dTreeLists *f;
        const int dz=4096;
        c=0;
        cmds[c++]=0x40;cmds[c++]=1;
        cmds[c++]=0x21;cmds[c++]=0x1FF<<10;
        c+=tree_quad(&cmds[c],-704,704,1843,2650,128,-1024,0,1024);
        c+=tree_quad(&cmds[c],-1056,1056,1120,2220,464,-1100,0,480);
        c+=tree_quad(&cmds[c],-1280,1280,406,1654,630,-1146,352,1024);
        c+=tree_quad(&cmds[c],-1024,1024,58,58,960,-960,544,448);
        cmds[c++]=0x41;
        tb[0]=dl_pack(lone,cmds,c)*4u;
        c=0;
        cmds[c++]=0x40;cmds[c++]=1;
        cmds[c++]=0x21;cmds[c++]=0x1FF<<10;
        c+=tree_quad(&cmds[c],-2048,2048,406,1654,630+dz,-1146+dz,0,1024);
        c+=tree_quad(&cmds[c],-2048,2048,58,58,960+dz,-960+dz,0,448);
        cmds[c++]=0x41;
        tb[1]=dl_pack(row,cmds,c)*4u;
        two[0]=lone;two[1]=row;
        f=NitroPort_Gx3dTreeLists(two,tb,2,64<<12);
        CHECK(f!=NULL);
        if(f){
            uint32_t nc=1;
            CHECK(NitroPort_Gx3dTreeCanopiesLit(f,1,0,4096,&nl)==NULL && NitroPort_Gx3dTreeCanopies(f,1,&nc)!=NULL && nc==0);
            lit=NitroPort_Gx3dTreeCanopiesLit(f,0,0,4096,&nl);
            CHECK(lit && nl);
            tree_view();
            n=tree_scene(lit,nl,both,sh,400);
            /* (three trees' three layers; the lowest's corners at the row's
             * trees, 32 units apart, as wide as the lone tree's) */
            CHECK(n==54 && tree_has(sh,n,-1280,406,630) && tree_has(sh,n,-1024-1280,406,630+dz) &&
                  tree_has(sh,n,1024+1280,406,630+dz) && tree_has(sh,n,1024-704,2650,-1024+dz));
            NitroPort_Gx3dFreeTreeLists(f);
        }
    }
    /* (however long the sun's: a tree's no more than twice its height) */
    CHECK(NitroPort_Gx3dTreeShadows(t,1,0,4096,4096*40,&nsh)!=NULL && nsh);

    /* facing: seen from above and behind (the field's camera: the
     * screen's up is the world's up and away), whichever side of the
     * trees' own layers is drawn, that side of their shadows is */
    {
        unsigned side;
        shadow=NitroPort_Gx3dTreeShadows(t,0,3547,2048,2048,&nsh);
        canopy=NitroPort_Gx3dTreeCanopies(t,0,&nb);
        for(side=1;side<=2;side++){
            unsigned drawn,laid;
            tree_view();
            drawn=tree_scene(canopy,nb,(side<<6)|(31u<<16),cut,400);
            laid=tree_scene(shadow,nsh,(side<<6)|(31u<<16),sh,400);
            CHECK((drawn==36 && laid==36) || (drawn==0 && laid==0));
            if(drawn)front++;else back++;
        }
        CHECK(front==1 && back==1);
    }
    /* Sent in parts (NitroPort_Gx3dTreeSend): the trees of a square of
     * the map (128 units a side: the tree at -32 units in one, the one at
     * 0 in the next) together, and a part the view can't see not sent.
     * All in view: every word, the scene as the whole list's. The view
     * moved 66 units to the right (the tree at -32 beyond its left side,
     * the other's left half in it): its part only, the scene still as
     * the whole list's there. Moved right away: nothing. The lit layers
     * the same (a row's two trees, at -16 and 16 units). */
    {
        static TreeCorner part[400];
        unsigned kind;
        for(kind=0;kind<2u;kind++){
            const void *list=kind?NitroPort_Gx3dTreeShadows(t,0,0,4096,2048,&nsh)
                                 :NitroPort_Gx3dTreeCanopiesLit(t,1,0,4096,&nsh);
            const uint32_t shape=kind?0u:1u,mark=kind?NITRO_GX3D_TAG_SHADE:NITRO_GX3D_TAG_CANOPY;
            int move;
            CHECK(list && nsh);
            for(move=0;move<3;move++){
                const int32_t dx=move==1?-4200:move==2?-40000:0;
                unsigned np,sent,same=1;
                tree_view_at(dx);
                NitroPort_Gx3dTag(mark);
                n=tree_scene(list,nsh,both,sh,400);
                tree_view_at(dx);
                NitroPort_GxDirectWrite(0x29,both);
                NitroPort_Gx3dTag(mark);
                sent=NitroPort_Gx3dTreeSend(t,shape,(int)kind);
                np=tree_scene(NULL,0,both,part,400);
                NitroPort_Gx3dTag(0);
                CHECK(np==n);
                for(i=0;i<n && i<np;i++)
                    same&=part[i].x==sh[i].x && part[i].y==sh[i].y && part[i].z==sh[i].z &&
                          part[i].r==sh[i].r && part[i].g==sh[i].g && part[i].b==sh[i].b;
                CHECK(same);
                if(move==0)CHECK(sent==nsh/4u && n);
                if(move==1)CHECK(sent && sent<nsh/4u && n);
                if(move==2)CHECK(!sent && !n);
            }
        }
        /* (the trunks' the same: all of them in view, none moved away) */
        {
            uint32_t ntr=0;
            unsigned np;
            NitroPort_Gx3dTreeShadows(t,0,0,4096,2048,&nsh);
            CHECK(NitroPort_Gx3dTreeTrunks(t,0,&ntr) && ntr);
            tree_view_at(0);
            NitroPort_GxDirectWrite(0x29,both);
            NitroPort_Gx3dTag(NITRO_GX3D_TAG_TRUNK);
            CHECK(NitroPort_Gx3dTreeSend(t,0,2)==ntr/4u);
            np=tree_scene(NULL,0,both,sh,400);
            CHECK(np==12);
            tree_view_at(-40000);
            NitroPort_GxDirectWrite(0x29,both);
            CHECK(NitroPort_Gx3dTreeSend(t,0,2)==0u);
            np=tree_scene(NULL,0,both,sh,400);
            NitroPort_Gx3dTag(0);
            CHECK(np==0);
            CHECK(!NitroPort_Gx3dTreeSend(t,0,3));
        }
        /* (none made for that shape: nothing sent) */
        CHECK(!NitroPort_Gx3dTreeSend(t,3,0) && !NitroPort_Gx3dTreeSend(NULL,0,1) && !NitroPort_Gx3dTreeSend(t,9,1));
    }
    NitroPort_Gx3dFreeTreeLists(t);
    NitroPort_Gx3dFreeTreeLists(NULL);

    /* the marks that only say how polygons are drawn: carried, the
     * polygons as any others (one beside the view not kept, nothing kept
     * whole) */
    reset_geometry();
    NitroPort_SetGroundShadows(1);
    swap_done();
    CHECK(NITRO_GX3D_TAG_IS_DRAW(NITRO_GX3D_TAG_SHADE) && NITRO_GX3D_TAG_IS_DRAW(NITRO_GX3D_TAG_CANOPY) &&
          !NITRO_GX3D_TAG_IS_DRAW(NITRO_GX3D_TAG_PROP|2u) && !NITRO_GX3D_TAG_IS_DRAW(0x3000u) &&
          !NITRO_GX3D_TAG_IS_PROP(NITRO_GX3D_TAG_SHADE) && !NITRO_GX3D_TAG_IS_ROUND(NITRO_GX3D_TAG_CANOPY));
    {
        const NitroGx3dScene *scene;
        NitroPort_Gx3dTag(NITRO_GX3D_TAG_SHADE);
        quad_at(-1000,both);
        quad_at(5000,both);
        NitroPort_Gx3dTag(NITRO_GX3D_TAG_CANOPY);
        quad_at(-1000,both);
        NitroPort_Gx3dTag(0);
        swap_done();
        scene=NitroPort_Gx3dScene();
        CHECK(scene && scene->count==4 && scene->tagged_count==0);
        if(scene && scene->count==4){
            CHECK(scene->triangles[0].tag==NITRO_GX3D_TAG_SHADE && scene->triangles[1].tag==NITRO_GX3D_TAG_SHADE);
            CHECK(scene->triangles[2].tag==NITRO_GX3D_TAG_CANOPY && scene->triangles[3].tag==NITRO_GX3D_TAG_CANOPY);
        }
    }
    NitroPort_SetGroundShadows(0);
    reset_geometry();
}
/* NitroPort_Gx3dTrimListRows: one list cut into rows by where each
 * polygon starts in z: the two lists together are the whole, each polygon
 * in one (rows of a map drawn again two ways, side by side). */
static void test_list_rows(void)
{
    uint32_t cmds[200], w[200]={0}, a[200], b[200];
    unsigned c=0,i,n;
    uint32_t na,nb;
    ListScene *raw=malloc(sizeof(*raw)), *one=malloc(sizeof(*one)), *two=malloc(sizeof(*two));
    if(!raw||!one||!two){CHECK(0);free(raw);free(one);free(two);return;}
    cmds[c++]=0x40;cmds[c++]=1;
    cmds[c++]=0x20;cmds[c++]=RGB(0,31,0);
    for(i=0;i<6;i++)c+=list_quad(&cmds[c],-1500,10+(int)i*10);   /* (z 10..11, 20..21, ...) */
    cmds[c++]=0x41;
    n=dl_pack(w,cmds,c);
    na=NitroPort_Gx3dTrimListRows(w,n*4u,a,sizeof(a),INT32_MIN,INT32_MAX,INT32_MIN,30,1);
    nb=NitroPort_Gx3dTrimListRows(w,n*4u,b,sizeof(b),INT32_MIN,INT32_MAX,INT32_MIN,30,0);   /* (the rest) */
    CHECK(na>0 && nb>0);
    list_scene(w,n,raw);
    list_scene(a,na/4u,one);
    list_scene(b,nb/4u,two);
    CHECK(raw->count==6);                         /* (a triangle each: list_quad's last vertex on its third) */
    CHECK(one->count==2 && two->count==4);        /* (z 10, 20 | 30, 40, 50, 60: a quad's start in one) */
    if(raw->count==6 && one->count==2 && two->count==4){
        CHECK(same_triangles(raw->tris,one->tris,2));
        CHECK(same_triangles(raw->tris+2,two->tris,4));
    }
    /* (rows in the middle, and the rest: those before and after) */
    na=NitroPort_Gx3dTrimListRows(w,n*4u,a,sizeof(a),INT32_MIN,INT32_MAX,20,45,1);
    nb=NitroPort_Gx3dTrimListRows(w,n*4u,b,sizeof(b),INT32_MIN,INT32_MAX,20,45,0);
    list_scene(a,na/4u,one);
    list_scene(b,nb/4u,two);
    CHECK(one->count==3 && two->count==3);        /* (20, 30, 40 | 10, 50, 60) */
    if(one->count==3 && two->count==3){
        CHECK(same_triangles(raw->tris+1,one->tris,3));
        CHECK(same_triangles(raw->tris,two->tris,1) && same_triangles(raw->tris+4,two->tris+1,2));
    }
    /* (and an x slab as NitroPort_Gx3dTrimList's: none reaching x 2000) */
    CHECK(NitroPort_Gx3dTrimListRows(w,n*4u,a,sizeof(a),2000,INT32_MAX,INT32_MIN,INT32_MAX,1)>0);
    list_scene(a,NitroPort_Gx3dTrimListRows(w,n*4u,a,sizeof(a),2000,INT32_MAX,INT32_MIN,INT32_MAX,1)/4u,one);
    CHECK(one->count==0);
    free(raw);free(one);free(two);
}
static void test_list_trimmed(void)
{
    const uint32_t lit=0x200u<<20;
    uint32_t cmds[600], w[600]={0};
    unsigned c=0,i,n,shadows;
    ListScene *raw=malloc(sizeof(*raw)), *culled=malloc(sizeof(*culled));
    if(!raw||!culled){CHECK(0);free(raw);free(culled);return;}
    /* A: 8 quads out of the view to the right (a texcoord, a colour, a
     * normal: lit), then one in it, its first vertex X/Y only (the Z of
     * the last one left out), without a colour of its own. */
    cmds[c++]=0x40;cmds[c++]=1;
    cmds[c++]=0x22;cmds[c++]=(16u<<16)|32u;
    cmds[c++]=0x20;cmds[c++]=RGB(0,31,0);
    for(i=0;i<8;i++){
        if(i==5){cmds[c++]=0x21;cmds[c++]=lit;}
        c+=list_quad(&cmds[c],6000+(int)i*100,100+(int)i);
    }
    cmds[c++]=0x25;cmds[c++]=word2(-3000,-3000);
    cmds[c++]=0x25;cmds[c++]=word2(-1000,-3000);
    cmds[c++]=0x25;cmds[c++]=word2(-1000,-1000);
    cmds[c++]=0x25;cmds[c++]=word2(-3000,-1000);
    cmds[c++]=0x41;
    /* C: 8 triangles out of the view (one group, the whole list), then a
     * list of one in it, X/Y only: the left-out ones' last Z. */
    cmds[c++]=0x40;cmds[c++]=0;
    cmds[c++]=0x20;cmds[c++]=RGB(0,0,31);
    for(i=0;i<8;i++){
        cmds[c++]=0x23;cmds[c++]=word2(6000,-3000);cmds[c++]=300;
        cmds[c++]=0x23;cmds[c++]=word2(9000,-3000);cmds[c++]=300;
        cmds[c++]=0x23;cmds[c++]=word2(7000,3000);cmds[c++]=301+i;
    }
    cmds[c++]=0x40;cmds[c++]=0;
    cmds[c++]=0x25;cmds[c++]=word2(0,0);
    cmds[c++]=0x25;cmds[c++]=word2(2000,0);
    cmds[c++]=0x25;cmds[c++]=word2(1000,2000);
    /* E: a strip out of the view, END, a triangle in it with its Z. */
    cmds[c++]=0x40;cmds[c++]=2;
    cmds[c++]=0x23;cmds[c++]=word2(6000,-2000);cmds[c++]=66;
    cmds[c++]=0x23;cmds[c++]=word2(6000,2000);cmds[c++]=66;
    cmds[c++]=0x23;cmds[c++]=word2(8000,0);cmds[c++]=77;
    cmds[c++]=0x41;
    cmds[c++]=0x40;cmds[c++]=0;
    cmds[c++]=0x25;cmds[c++]=word2(-3000,1000);
    cmds[c++]=0x25;cmds[c++]=word2(-1000,1000);
    cmds[c++]=0x25;cmds[c++]=word2(-2000,3000);
    cmds[c++]=0x41;
    /* F: a quad far beyond the right side (past the sun shadows' reach). */
    cmds[c++]=0x40;cmds[c++]=1;
    c+=list_quad(&cmds[c],20000,9);
    cmds[c++]=0x41;
    CHECK(c<=sizeof(cmds)/sizeof(cmds[0]));
    n=dl_pack(w,cmds,c);
    {
        uint32_t cut[600];
        uint32_t bytes=NitroPort_Gx3dTrimList(w,n*4u,cut,sizeof(cut),0,-4096,4096);
        CHECK(bytes>0 && bytes<n*4u);              /* (smaller: A's 8 quads, C's 8, E's strip, F gone) */
        list_scene(w,n,raw);
        list_scene(cut,bytes/4u,culled);
        CHECK(raw->count==4);
        CHECK(culled->count==raw->count);
        if(culled->count==raw->count)CHECK(same_triangles(raw->tris,culled->tris,raw->count));
        /* (no room: 0, the whole list drawn) */
        CHECK(NitroPort_Gx3dTrimList(w,n*4u,cut,16u,0,-4096,4096)==0);
        /* the other way: what's left out is what's in the view */
        bytes=NitroPort_Gx3dTrimList(w,n*4u,cut,sizeof(cut),0,5000,30000);
        CHECK(bytes>0);
        list_scene(cut,bytes/4u,culled);
        CHECK(culled->count==0);
    }
    /* With the shadows: A's 8 quads, C's 8 triangles, E's, all in their
     * reach beside the view, kept for them; on the thread too, which
     * passes over lists out of the view. */
    NitroPort_SetSunShadows(1);
    NitroPort_SetShadowReach(1);
    list_scene(w,n,raw);
    CHECK(raw->shadows>=25u);
    NitroPort_SetSunShadows(0);
    NitroPort_SetShadowReach(0);
    /* (what the in-view polygons carry from those left out) */
    if(raw->count==4){
        CHECK(raw->tris[0].v[0].clip[2]==108);              /* A's last Z */
        CHECK(raw->tris[0].v[0].color!=RGB(0,31,0));        /* (lit) */
    }
    free(raw);free(culled);
}
/* The clock scenes are stamped with (the platform's: the 3DS counts
 * V-blanks; 0 here unless a test sets it). */
static uint32_t sTestStamp;
uint32_t NitroPort_Gx3dStamp(void){return sTestStamp;}
/* The thread a scene behind (the game has ended the next one already): no
 * in-between scene for it (counted), rather than the scene after the next
 * left out. Only late (the 2D's drawing on its core held it up), or caught
 * up: one. */
static void test_mid_left_out_behind(void)
{
    const NitroGx3dScene *scene;
    uint32_t left0,left;
    const uint32_t opaque=(3u<<6)|(31u<<16);
    reset_geometry();
    NitroPort_Gx3dSetInterpolation(1);
    sTestStamp=10;
    swap_done();
    quad_at(-3000,opaque);
    swap_done();
    quad_at(-2800,opaque);
    swap();
    scene=NitroPort_Gx3dScene();
    CHECK(NitroPort_Gx3dMidOf(scene)!=NULL);          /* (caught up) */
    NitroPort_Gx3dMidWork(NULL,NULL,&left0);
    sHold=1;                                          /* the thread stops... */
    quad_at(-2600,opaque);
    swap();                                           /* (ended at V-blank 10) */
    sTestStamp=11;                                    /* ...and gets to it a V-blank later */
    sHold=0;sem_post(&sGate);
    scene=NitroPort_Gx3dScene();
    CHECK(scene->count==2);
    CHECK(NitroPort_Gx3dMidOf(scene)!=NULL);          /* (late, but nothing after it yet: kept) */
    NitroPort_Gx3dMidWork(NULL,NULL,&left);
    CHECK(left==left0);
    sHold=1;                                          /* the thread stops... */
    quad_at(-2400,opaque);
    swap();
    quad_at(-2200,opaque);
    swap();                                           /* ...and the game ends the next one too */
    sTestStamp=14;
    sHold=0;sem_post(&sGate);
    scene=NitroPort_Gx3dScene();
    NitroPort_Gx3dMidWork(NULL,NULL,&left);
    CHECK(left==left0+1u);                            /* (the first: a scene behind) */
    CHECK(scene->count==2 && NitroPort_Gx3dMidOf(scene)!=NULL);   /* (the second: caught up) */
    quad_at(-2000,opaque);
    swap();
    scene=NitroPort_Gx3dScene();
    CHECK(NitroPort_Gx3dMidOf(scene)!=NULL);          /* (caught up again) */
    sTestStamp=0;
    NitroPort_Gx3dSetInterpolation(0);
}
/* Whether a scene from before the game's newest SWAP_BUFFERS may still be
 * read (OS_Halt does the texture transfers queued for the V-blank early
 * only when none may): the thread hasn't got to it, or a consumer is
 * reading it or hasn't taken it. */
static void test_earlier_scene_unread(void)
{
    const NitroGx3dScene *scene;
    uint32_t seen=0;
    reset_geometry();
    NitroPort_Gx3dScene();                 /* done, and read */
    CHECK(!NitroPort_Gx3dEarlierSceneUnread());
    sHold=1;                               /* the thread stops */
    triangle(0,RGB(31,0,0));swap();        /* A: nothing before it */
    CHECK(!NitroPort_Gx3dEarlierSceneUnread());
    triangle(0,RGB(0,31,0));swap();        /* B: A not done yet */
    CHECK(NitroPort_Gx3dEarlierSceneUnread());
    sHold=0;sem_post(&sGate);
    NitroPort_Gx3dScene();
    CHECK(!NitroPort_Gx3dEarlierSceneUnread());
    swap();                                /* C (left out: B was behind) */
    triangle(0,RGB(0,0,31));swap();        /* D */
    NitroPort_Gx3dScene();
    scene=NitroPort_Gx3dAcquireScene(&seen); /* a consumer reading D... */
    CHECK(scene!=NULL);
    triangle(0,RGB(31,31,0));swap();       /* ...when E is ended */
    CHECK(NitroPort_Gx3dEarlierSceneUnread());
    NitroPort_Gx3dReleaseScene(scene);
    CHECK(!NitroPort_Gx3dEarlierSceneUnread());
    NitroPort_Gx3dScene();
}
/* A scene's 3D registers are the game's at its SWAP_BUFFERS: what the
 * game sets for its next scene (here before the thread has even got to
 * this one) isn't the scene's. */
static void test_scene_registers(void)
{
    const NitroGx3dScene *scene;
    uint32_t clear, fog;
    reset_geometry();
    NitroPort_Gx3dScene();                 /* (caught up) */
    sHold=1;
    write32(0x350,0x001F7C1Fu);            /* CLEAR_COLOR: alpha 31, magenta */
    write32(0x358,0x000003E0u);            /* FOG_COLOR: green */
    write32(0x60,0x0089u);                 /* DISP3DCNT: textures, blending, fog */
    triangle(0,RGB(31,0,0));swap();
    write32(0x350,0x00000000u);            /* (the next scene's) */
    write32(0x358,0x0000001Fu);
    write32(0x60,0x0001u);
    sHold=0;sem_post(&sGate);
    scene=NitroPort_Gx3dScene();
    memcpy(&clear,&scene->regs3d[0x350-NITRO_GX3D_REGS_AT],4);
    memcpy(&fog,&scene->regs3d[0x358-NITRO_GX3D_REGS_AT],4);
    CHECK(clear==0x001F7C1Fu);
    CHECK(fog==0x000003E0u);
    CHECK((scene->disp3dcnt&0xFFFFu)==0x0089u);
    write32(0x60,0);
    write32(0x358,0);
}
/* A model's shadow's outline: a box 16 units wide, 8 deep and 10 tall on
 * the ground, the light moving a vertex 1 to the right and 0.5 towards the
 * camera for each unit up: the hull of its floor and its top moved 10 and
 * 5: six corners, in order round it; a corner inside left out; at most as
 * many as asked. */
static void test_shadow_hull(void)
{
    static uint32_t cmds[80],list[80];
    const void *lists[1];
    uint32_t bytes[1];
    int32_t out[16][3];
    unsigned c=0,n,i,top=0;
    int64_t area=0;
    cmds[c++]=0x40;cmds[c++]=1;
    c+=tree_quad(&cmds[c],-512,512,0,0,256,-256,0,0);          /* (the floor) */
    c+=tree_quad(&cmds[c],-512,512,640,640,256,-256,0,0);      /* (the top) */
    c+=tree_quad(&cmds[c],-100,100,300,300,50,-50,0,0);        /* (inside) */
    cmds[c++]=0x41;
    bytes[0]=dl_pack(list,cmds,c)*4u;
    lists[0]=list;
    n=NitroPort_Gx3dShadowHull(lists,bytes,1,4096,2048,0,out,16);
    CHECK(n==6);
    for(i=0;i<n;i++){
        const int32_t *p=out[i],*q=out[(i+1u)%n];
        area+=(int64_t)p[0]*q[1]-(int64_t)q[0]*p[1];
        if(p[2]==640)top++;
        CHECK((p[2]==0 && abs(p[0])==512 && abs(p[1])==256) || (p[2]==640 && abs(p[0]-640)==512 && abs(p[1]-320)==256));
    }
    /* (the floor's 1024 x 512, and what its two far sides sweep: 640 x 512 + 320 x 1024) */
    CHECK(top==3 && (area==2*(1024*512+640*512+320*1024) || area==-2*(1024*512+640*512+320*1024)));
    CHECK(NitroPort_Gx3dShadowHull(lists,bytes,1,4096,2048,0,out,4)==4);
    CHECK(NitroPort_Gx3dShadowHull(lists,bytes,1,0,0,0,out,16)==4);
    /* (a second list lying flat on the ground, far to the side: with it
     * the hull reaches there; told how high flat is, it isn't looked at) */
    {
        static uint32_t flat[40];
        const void *two[2];
        uint32_t tb[2];
        c=0;
        cmds[c++]=0x40;cmds[c++]=1;
        c+=tree_quad(&cmds[c],2000,3000,10,10,256,-256,0,0);
        cmds[c++]=0x41;
        tb[1]=dl_pack(flat,cmds,c)*4u;tb[0]=bytes[0];
        two[0]=list;two[1]=flat;
        n=NitroPort_Gx3dShadowHull(two,tb,2,4096,2048,0,out,16);
        top=0;
        for(i=0;i<n;i++)if(out[i][0]>=2900)top++;
        CHECK(n>=5 && top==2);
        n=NitroPort_Gx3dShadowHull(two,tb,2,4096,2048,96,out,16);
        top=0;
        for(i=0;i<n;i++)if(out[i][0]>=2000 && out[i][2]==10)top++;
        CHECK(n==6 && top==0);
    }
    CHECK(NitroPort_Gx3dShadowHull(NULL,bytes,1,0,0,0,out,16)==0 && NitroPort_Gx3dShadowHull(lists,bytes,1,0,0,0,out,2)==0);
}

/* The same in parts: two boxes far apart, two hulls (the bigger first);
 * told they're near enough (a bigger join), one; a fence round a yard
 * (four standing sides, nothing over it), none. */
static void test_shadow_hull_parts(void)
{
    static uint32_t cmds[200],list[200];
    const void *lists[1];
    uint32_t bytes[1],corners[4];
    int32_t out[4*16][3];
    unsigned c=0,n,i;
    cmds[c++]=0x40;cmds[c++]=1;
    c+=tree_quad(&cmds[c],-512,512,0,0,256,-256,0,0);          /* (a box 16 x 8 x 10) */
    c+=tree_quad(&cmds[c],-512,512,640,640,256,-256,0,0);
    c+=tree_quad(&cmds[c],4488,5000,0,0,128,-128,0,0);         /* (another, smaller, 5000 away) */
    c+=tree_quad(&cmds[c],4488,5000,320,320,128,-128,0,0);
    cmds[c++]=0x41;
    bytes[0]=dl_pack(list,cmds,c)*4u;
    lists[0]=list;
    n=NitroPort_Gx3dShadowHullParts(lists,bytes,1,4096,2048,0,256,out,16,corners,4);
    CHECK(n==2 && corners[0]==6 && corners[1]==6);
    /* (a box is no picture standing up: NitroPort_Gx3dListsFlat) */
    CHECK(NitroPort_Gx3dListsFlat(lists,bytes,1,0,64)==0);
    {
        /* A model that is one quad standing up, leaning back (the Hallowed
         * Tower's, Eterna's bikes'): a picture, no shape for an outline's
         * shadow (2026-11-12, "the shadow from the tomb is a square"). So
         * with its painted shadow lying flat under it, left out by its
         * height; not with a second quad across it; a second one a
         * little off its plane still is, one well off it isn't; under 3
         * vertices: no. */
        static uint32_t fc[200],fl[200];
        const void *one[1];
        uint32_t fb[1];
        unsigned fn=0;
        fc[fn++]=0x40;fc[fn++]=1;
        fn+=tree_quad(&fc[fn],-512,512,0,640,0,-320,0,0);
        fc[fn++]=0x41;
        fb[0]=dl_pack(fl,fc,fn)*4u;one[0]=fl;
        CHECK(NitroPort_Gx3dListsFlat(one,fb,1,0,64)==1);
        fn-=1;
        fn+=tree_quad(&fc[fn],-600,600,0,0,200,-400,0,0);       /* (flat on the ground) */
        fc[fn++]=0x41;
        fb[0]=dl_pack(fl,fc,fn)*4u;
        CHECK(NitroPort_Gx3dListsFlat(one,fb,1,0,64)==0);
        fn=0;
        fc[fn++]=0x40;fc[fn++]=1;
        fn+=tree_quad(&fc[fn],-512,512,0,640,0,-320,0,0);
        fn+=tree_quad(&fc[fn],0,0,0,640,512,-512,0,0);          /* (across it) */
        fc[fn++]=0x41;
        fb[0]=dl_pack(fl,fc,fn)*4u;
        CHECK(NitroPort_Gx3dListsFlat(one,fb,1,0,64)==0);
        fn=0;
        fc[fn++]=0x40;fc[fn++]=1;
        fn+=tree_quad(&fc[fn],-512,512,0,640,0,-320,0,0);
        fn+=tree_quad(&fc[fn],-512,512,0,640,8,-312,0,0);       /* (7 off its plane) */
        fc[fn++]=0x41;
        fb[0]=dl_pack(fl,fc,fn)*4u;
        CHECK(NitroPort_Gx3dListsFlat(one,fb,1,0,64)==1);
        fn-=21;
        fn+=tree_quad(&fc[fn],-512,512,0,640,400,80,0,0);       /* (358 off it) */
        fc[fn++]=0x41;
        fb[0]=dl_pack(fl,fc,fn)*4u;
        CHECK(NitroPort_Gx3dListsFlat(one,fb,1,0,64)==0);
        fn=0;
        fc[fn++]=0x40;fc[fn++]=0;
        fc[fn++]=0x23;fc[fn++]=word2(0,0);fc[fn++]=0;
        fc[fn++]=0x23;fc[fn++]=word2(100,0);fc[fn++]=0;
        fc[fn++]=0x41;
        fb[0]=dl_pack(fl,fc,fn)*4u;
        CHECK(NitroPort_Gx3dListsFlat(one,fb,1,0,64)==0);
    }
    for(i=0;i<corners[0];i++)CHECK(out[i][0]<2000);
    for(i=0;i<corners[1];i++)CHECK(out[16+i][0]>=4488);
    CHECK(NitroPort_Gx3dShadowHullParts(lists,bytes,1,4096,2048,0,8192,out,16,corners,4)==1 && corners[0]>=6);
    CHECK(NitroPort_Gx3dShadowHullParts(lists,bytes,1,4096,2048,0,256,out,16,corners,1)==1 && out[0][0]<2000);
    /* on ground 320 up (the box's top 640): moved by its height over that,
     * half as far (x to 512 + 320); 640 up, as it stands (x to 512) */
    {
        int32_t hi=-100000;
        CHECK(NitroPort_Gx3dShadowHullPartsFrom(lists,bytes,1,4096,2048,0,256,320,out,16,corners,1)==1);
        for(i=0;i<corners[0];i++)if(out[i][0]>hi)hi=out[i][0];
        CHECK(hi==832);
        hi=-100000;
        CHECK(NitroPort_Gx3dShadowHullPartsFrom(lists,bytes,1,4096,2048,0,256,640,out,16,corners,1)==1);
        for(i=0;i<corners[0];i++)if(out[i][0]>hi)hi=out[i][0];
        CHECK(hi==512);
        hi=-100000;
        CHECK(NitroPort_Gx3dShadowHullPartsFrom(lists,bytes,1,4096,2048,0,256,0,out,16,corners,1)==1);
        for(i=0;i<corners[0];i++)if(out[i][0]>hi)hi=out[i][0];
        CHECK(hi==1152);
    }
    c=0;
    cmds[c++]=0x40;cmds[c++]=1;
    c+=tree_quad(&cmds[c],-2000,2000,0,200,2000,2000,0,0);     /* (a fence's four sides, standing) */
    c+=tree_quad(&cmds[c],-2000,2000,0,200,-2000,-2000,0,0);
    c+=tree_quad(&cmds[c],-2000,-2000,0,200,-2000,2000,0,0);
    c+=tree_quad(&cmds[c],2000,2000,0,200,-2000,2000,0,0);
    cmds[c++]=0x41;
    bytes[0]=dl_pack(list,cmds,c)*4u;
    CHECK(NitroPort_Gx3dShadowHullParts(lists,bytes,1,4096,2048,0,256,out,16,corners,4)==0);
    CHECK(NitroPort_Gx3dShadowHullParts(NULL,bytes,1,0,0,0,256,out,16,corners,4)==0);
}

static void test_wall_tint(void)
{
    /* A building's walls (NITRO_GX3D_TAG_WALLS: the light's way in bits 16
     * to 23 and 8 to 15, 127ths, to the right and towards the camera): a
     * triangle's colour times how it faces the sun, from its own corners,
     * the same for a painted wall (a COLOR) and one lit by its NORMAL. Its
     * facing: the side the camera sees (here the camera to the right and
     * in front: the view's depth falls towards +x and +z), whichever way
     * round its corners come. The sun's side 1.30, 1.25, 1.12; the far
     * side 0.50, 0.52, 0.58; a roof as it is; halved (the renderer draws
     * them at twice their colour). A COLOR of 20: 13, 13, 11 in the sun,
     * 5, 5, 6 away from it, 10 on the roof; without the mark, 20. Lit by
     * the material's own light, 16: 4, 4, 5 away from the sun. */
    static uint32_t cmds[64],list[64];
    static TreeCorner out[16];
    static const int32_t view[16]={ONE,0,0,-512, 0,2349,839,0, 0,-3355,587,-1024, 0,0,0,ONE};
    static const int16_t faces[4][4][3]={
        {{256,0,-256},{256,0,256},{256,512,256},{256,512,-256}},      /* right: +x */
        {{256,512,-256},{256,512,256},{256,0,256},{256,0,-256}},      /* the same, the other way round */
        {{-256,0,256},{256,0,256},{256,512,256},{-256,512,256}},      /* front: +z */
        {{-256,512,-256},{256,512,-256},{256,512,256},{-256,512,256}} /* roof: +y */
    };
    /* (mark 2: standing in another building's shadow, every side 0.61,
     * 0.63, 0.72: 6, 6, 7 of 20; mark 3: see-through (alpha 20), as it is:
     * 10, halved) */
    static const struct { unsigned face; int wx, wz; int normal, mark; unsigned r, g, b; } cases[]={
        {0,127,0,0,1,5,5,6},{1,127,0,0,1,5,5,6},{0,-127,0,0,1,13,13,11},{1,-127,0,0,1,13,13,11},
        {2,0,127,0,1,5,5,6},{2,0,-127,0,1,13,13,11},{3,127,0,0,1,10,10,10},{3,0,127,0,1,10,10,10},
        {0,127,0,0,0,20,20,20},{0,127,0,1,1,4,4,5},
        {0,-127,0,0,2,6,6,7},{3,127,0,0,2,6,6,7},{0,127,0,0,3,10,10,10}
    };
    const uint32_t both=(3u<<6)|(31u<<16),emission=(16u|(16u<<5)|(16u<<10))<<16;
    unsigned c,n,k,j,v;
    uint32_t nb;
    NitroPort_SetGroundShadows(1);
    for(k=0;k<sizeof(cases)/sizeof(cases[0]);k++){
        int same=1;
        c=0;
        cmds[c++]=0x40;cmds[c++]=1;
        if(cases[k].normal){cmds[c++]=0x21;cmds[c++]=511u;}
        else{cmds[c++]=0x20;cmds[c++]=RGB(20,20,20);}
        for(v=0;v<4u;v++){
            const int16_t *p=faces[cases[k].face][v];
            cmds[c++]=0x23;cmds[c++]=word2(p[0],p[1]);cmds[c++]=(uint16_t)p[2];
        }
        cmds[c++]=0x41;
        nb=dl_pack(list,cmds,c)*4u;
        reset_geometry();
        NitroPort_GxDirectWrite(0x10,0);
        for(j=0;j<16;j++)NitroPort_GxDirectWrite(0x16,(uint32_t)view[j]);
        NitroPort_GxDirectWrite(0x10,2);
        swap_done();
        NitroPort_GxDirectWrite(0x31,emission);
        if(cases[k].mark)NitroPort_Gx3dTag(NITRO_GX3D_TAG_WALLS|((uint32_t)(uint8_t)cases[k].wx<<16)|((uint32_t)(uint8_t)cases[k].wz<<8)|
                                           (cases[k].mark==2?NITRO_GX3D_TAG_WALLS_SHADED:0u));
        n=tree_scene(list,nb,cases[k].mark==3?(both&~(31u<<16))|(20u<<16):both,out,16);
        NitroPort_Gx3dTag(0);
        for(j=0;j<n;j++)same&=out[j].r==cases[k].r && out[j].g==cases[k].g && out[j].b==cases[k].b;
        CHECK(n==6 && same);
        if(n!=6 || !same)printf("  wall case %u: %u corners, %u %u %u\n",k,n,n?out[0].r:0u,n?out[0].g:0u,n?out[0].b:0u);
    }
    CHECK(NITRO_GX3D_TAG_IS_WALLS(NITRO_GX3D_TAG_WALLS|(127u<<16)|(64u<<8)) && !NITRO_GX3D_TAG_IS_WALLS(NITRO_GX3D_TAG_CANOPY) &&
          !NITRO_GX3D_TAG_IS_WALLS(NITRO_GX3D_TAG_GROUND) && !NITRO_GX3D_TAG_IS_SHADE(NITRO_GX3D_TAG_WALLS));
    CHECK(NITRO_GX3D_TAG_IS_SHADE(NITRO_GX3D_TAG_TRUNK) && NITRO_GX3D_TAG_IS_DRAW(NITRO_GX3D_TAG_TRUNK));
    /* The in-between scenes the same: a wall in two scenes, moved a little,
     * the light to the right: the scene between has it 5, 5, 6 too (first
     * as recorded, untinted: every other frame unshaded, a flicker) */
    {
        const NitroGx3dScene *mid,*scene;
        unsigned matched=0,polygons=0,step;
        int same=1;
        reset_geometry();
        NitroPort_Gx3dSetInterpolation(1);
        swap_done();
        for(step=0;step<3u;step++){
            c=0;
            cmds[c++]=0x40;cmds[c++]=1;
            cmds[c++]=0x20;cmds[c++]=RGB(20,20,20);
            for(v=0;v<4u;v++){
                const int16_t *p=faces[0][v];
                cmds[c++]=0x23;cmds[c++]=word2((int16_t)(p[0]-16*(int)step),p[1]);cmds[c++]=(uint16_t)p[2];
            }
            cmds[c++]=0x41;
            nb=dl_pack(list,cmds,c)*4u;
            NitroPort_GxDirectWrite(0x10,0);
            for(j=0;j<16;j++)NitroPort_GxDirectWrite(0x16,(uint32_t)view[j]);
            NitroPort_GxDirectWrite(0x10,2);
            NitroPort_GxDirectWrite(0x29,both);
            NitroPort_Gx3dTag(NITRO_GX3D_TAG_WALLS|(127u<<16));
            NitroPort_GxFifoWords(list,nb/4u);
            NitroPort_Gx3dTag(0);
            swap_done();
        }
        scene=NitroPort_Gx3dScene();
        mid=NitroPort_Gx3dMidScene(&matched,&polygons);
        CHECK(scene && scene->count==2 && mid && mid->count==2 && matched==1);
        for(j=0;scene && mid && j<2u && j<mid->count;j++)
            for(v=0;v<3u;v++){
                same&=(mid->triangles[j].v[v].color&0x7FFFu)==(5u|(5u<<5)|(6u<<10));
                same&=(scene->triangles[j].v[v].color&0x7FFFu)==(5u|(5u<<5)|(6u<<10));
            }
        CHECK(same);
        NitroPort_Gx3dSetInterpolation(0);
    }
    NitroPort_SetGroundShadows(0);
}

/* The shade map (port_shademap.c): a box's columns from its list
 * (NitroPort_Gx3dListTriangles), its shade on flat ground for a light
 * going to +x, one unit along for each unit down. */
static int shade_ground(void *ctx, int32_t hint, int32_t x, int32_t z, int32_t *y)
{
    (void)ctx; (void)hint; (void)x; (void)z;
    *y = 0;
    return 1;
}
/* (a ledge: the ground 8 units lower past x = *ctx) */
static int shade_ledge(void *ctx, int32_t hint, int32_t x, int32_t z, int32_t *y)
{
    (void)hint; (void)z;
    *y = x > *(const int32_t *)ctx ? -8 * 4096 : 0;
    return 1;
}
static uint32_t box_list(uint32_t *w, int32_t top)
{
    /* (x and z -1..1 in the list's units, 4096 to one: -2..2 world units
     * at posScale 2; y 0..top) */
    static const int corners[5][4][3] = {
        { {-1,0,-1},{1,0,-1},{1,1,-1},{-1,1,-1} }, { {-1,0,1},{1,0,1},{1,1,1},{-1,1,1} },
        { {-1,0,-1},{-1,0,1},{-1,1,1},{-1,1,-1} }, { {1,0,-1},{1,0,1},{1,1,1},{1,1,-1} },
        { {-1,1,-1},{1,1,-1},{1,1,1},{-1,1,1} },
    };
    uint32_t n = 0;
    int f, v;
    w[n++] = 0x40u; w[n++] = 1u;   /* BEGIN_VTXS, quads */
    for (f = 0; f < 5; f++)
        for (v = 0; v < 4; v++) {
            const int32_t x = corners[f][v][0] * 4096, y = corners[f][v][1] * top, z = corners[f][v][2] * 4096;
            w[n++] = 0x23u;
            w[n++] = ((uint32_t)x & 0xFFFFu) | ((uint32_t)y << 16);
            w[n++] = (uint32_t)z & 0xFFFFu;
        }
    w[n++] = 0x41u;
    return n;
}
static void test_shade_map(void)
{
    static uint32_t list[128], flat[128];
    static int32_t tris[16][3][3];
    const void *lists[1] = { list }, *flats[1] = { flat };
    uint32_t bytes[1], flatBytes[1], words = 0;
    const int32_t way[3] = { 4096, 0, 4096 };
    const int32_t at = 100 * 4096;
    int32_t origin[3];
    int i;

    /* (16 world units tall, 4 across: the list's units are half a world unit at posScale 2) */
    bytes[0] = box_list(list, 8 * 4096 - 1) * 4u;
    flatBytes[0] = box_list(flat, 1024) * 4u;
    CHECK(NitroPort_Gx3dListTriangles(lists, bytes, 1, 0, tris, 16) == 10);
    CHECK(tris[0][0][0] == -4096 && tris[0][0][1] == 0 && tris[0][0][2] == -4096);
    CHECK(NitroPort_Gx3dListTriangles(flats, flatBytes, 1, 2048, tris, 16) == 0);   /* (lying flat: left out) */

    NitroPort_ShadeReset();
    NitroPort_ShadeFrame(at, at, way);
    CHECK(NitroPort_ShadeCaster(list, lists, bytes, 1, 2 * 4096, 0, at, 0, at, 4096, 4096, 4096));
    CHECK(!NitroPort_ShadeCaster(flat, flats, flatBytes, 1, 2 * 4096, 2048, at + 64 * 4096, 0, at, 4096, 4096, 4096));
    for (i = 0; i < 4 && !NitroPort_ShadeWork(shade_ground, NULL, 100000); i++) {
    }
    CHECK(NitroPort_ShadeList(&words, origin) != NULL && words > 0);
    CHECK(NitroPort_ShadeAt(at, at) == 255);                  /* (under it) */
    CHECK(NitroPort_ShadeAt(at + 4 * 4096, at) == 255);       /* (beside it, the light's way) */
    CHECK(NitroPort_ShadeAt(at + 20 * 4096, at) == 0);        /* (past its top's reach) */
    CHECK(NitroPort_ShadeAt(at - 6 * 4096, at) == 0);         /* (the sun's side) */
    CHECK(NitroPort_ShadeAt(at + 4 * 4096, at + 6 * 4096) == 0);
    /* (the player gone on 9 tiles: the grid moves, what it had kept moved
     * with it; the same shade where it was) */
    {
        const int32_t far = at + 9 * 16 * 4096;
        NitroPort_ShadeFrame(far, at, way);
        CHECK(NitroPort_ShadeCaster(list, lists, bytes, 1, 2 * 4096, 0, at, 0, at, 4096, 4096, 4096));
        for (i = 0; i < 4 && !NitroPort_ShadeWork(shade_ground, NULL, 100000); i++) {
        }
        CHECK(NitroPort_ShadeAt(at, at) == 255);
        CHECK(NitroPort_ShadeAt(at + 4 * 4096, at) == 255);
        CHECK(NitroPort_ShadeAt(at + 20 * 4096, at) == 0);
        CHECK(NitroPort_ShadeAt(at - 6 * 4096, at) == 0);
        CHECK(NitroPort_ShadeAt(at + 4 * 4096, at + 6 * 4096) == 0);
        NitroPort_ShadeFrame(at, at, way);
        CHECK(NitroPort_ShadeCaster(list, lists, bytes, 1, 2 * 4096, 0, at, 0, at, 4096, 4096, 4096));
        for (i = 0; i < 4 && !NitroPort_ShadeWork(shade_ground, NULL, 100000); i++) {
        }
        CHECK(NitroPort_ShadeAt(at, at) == 255 && NitroPort_ShadeAt(at + 20 * 4096, at) == 0);
    }
    /* (a little work a frame: a caster done a row of its box at a time,
     * the same shade in the end) */
    {
        int frames = 0;
        NitroPort_ShadeReset();
        NitroPort_ShadeFrame(at, at, way);
        CHECK(NitroPort_ShadeCaster(list, lists, bytes, 1, 2 * 4096, 0, at, 0, at, 4096, 4096, 4096));
        while (frames < 1000 && !NitroPort_ShadeWork(shade_ground, NULL, 50)) frames++;
        CHECK(frames > 3 && frames < 1000);
        CHECK(NitroPort_ShadeAt(at, at) == 255 && NitroPort_ShadeAt(at + 4 * 4096, at) == 255);
        CHECK(NitroPort_ShadeAt(at + 20 * 4096, at) == 0 && NitroPort_ShadeAt(at - 6 * 4096, at) == 0);
    }
    /* (a caster gone, its map let go: its shade taken off, the other's
     * where they met kept) */
    {
        const int32_t other = at + 40 * 4096;
        int f;
        NitroPort_ShadeReset();
        NitroPort_ShadeFrame(at, at, way);
        CHECK(NitroPort_ShadeCaster(list, lists, bytes, 1, 2 * 4096, 0, at, 0, at, 4096, 4096, 4096));
        CHECK(NitroPort_ShadeCaster(list, lists, bytes, 1, 2 * 4096, 0, other, 0, at, 4096, 4096, 4096));
        for (i = 0; i < 4 && !NitroPort_ShadeWork(shade_ground, NULL, 100000); i++) {
        }
        CHECK(NitroPort_ShadeAt(other + 4 * 4096, at) == 255);
        for (f = 0; f < 70; f++) {
            NitroPort_ShadeFrame(at, at, way);
            CHECK(NitroPort_ShadeCaster(list, lists, bytes, 1, 2 * 4096, 0, at, 0, at, 4096, 4096, 4096));
            NitroPort_ShadeWork(shade_ground, NULL, 100000);
        }
        CHECK(NitroPort_ShadeAt(other + 4 * 4096, at) == 0);
        CHECK(NitroPort_ShadeAt(at, at) == 255 && NitroPort_ShadeAt(at + 4 * 4096, at) == 255);
    }
    /* (a character standing there darkened as a building in another's
     * shadow is, by how strong the sun is; in the sun not at all) */
    {
        const NitroShadowSun sun = { 45.0f, 90.0f };
        NitroPort_SetGroundShadows(1);
        NitroPort_SetSunNow(&sun, 1.0f);
        CHECK(NitroPort_ShadeDim(255) == (155u | 160u << 8 | 183u << 16));
        CHECK(NitroPort_ShadeDimAt(at, at) == NitroPort_ShadeDim(255));
        CHECK(NitroPort_ShadeDimAt(at - 6 * 4096, at) == 0);
        NitroPort_SetSunNow(&sun, 0.5f);
        CHECK(NitroPort_ShadeDim(255) == (205u | 207u << 8 | 219u << 16));
        NitroPort_SetSunNow(NULL, 0.0f);
        CHECK(NitroPort_ShadeDim(255) == 0);   /* (no sun) */
        NitroPort_SetGroundShadows(0);
    }
    /* (a tree turned round its middle: a trunk a unit across 4 up, its
     * leaves 6 units across from 4 to 12 up) */
    {
        uint8_t radius[16] = { 0 };
        for (i = 0; i < 12; i++) radius[i] = i < 4 ? 4 : 24;
        NitroPort_ShadeReset();
        NitroPort_ShadeFrame(at, at, way);
        CHECK(NitroPort_ShadeSolid(1234u, radius, 16, at, 0, at, 4096));
        CHECK(NitroPort_ShadeSolid(1234u, radius, 16, at, 0, at, 4096));   /* (the same one: kept once) */
        for (i = 0; i < 4 && !NitroPort_ShadeWork(shade_ground, NULL, 100000); i++) {
        }
        {
            unsigned casters = 0, models = 0;
            NitroPort_ShadeStats(&casters, &models, NULL, NULL, NULL);
            CHECK(casters == 1 && models == 1);
        }
        CHECK(NitroPort_ShadeAt(at, at) == 255);                 /* (its trunk) */
        CHECK(NitroPort_ShadeAt(at + 8 * 4096, at) == 255);      /* (its leaves') */
        CHECK(NitroPort_ShadeAt(at + 14 * 4096, at) == 255);
        CHECK(NitroPort_ShadeAt(at + 20 * 4096, at) == 0);       /* (past its top's reach) */
        CHECK(NitroPort_ShadeAt(at - 8 * 4096, at) == 0);        /* (the sun's side) */
        CHECK(NitroPort_ShadeAt(at + 8 * 4096, at + 9 * 4096) == 0);
        /* (past a ledge 8 units down its shade falls 8 further on) */
        {
            const int32_t edge = at + 10 * 4096;
            NitroPort_ShadeReset();
            NitroPort_ShadeFrame(at, at, way);
            CHECK(NitroPort_ShadeSolid(1234u, radius, 16, at, 0, at, 4096));
            for (i = 0; i < 4 && !NitroPort_ShadeWork(shade_ledge, (void *)&edge, 100000); i++) {
            }
            CHECK(NitroPort_ShadeAt(at + 8 * 4096, at) == 255);   /* (still on its own ground) */
            CHECK(NitroPort_ShadeAt(at + 18 * 4096, at) == 255);  /* (below: further on) */
            CHECK(NitroPort_ShadeAt(at + 30 * 4096, at) == 0);    /* (past its top's reach from there) */
        }
    }
    /* (no sun: nothing drawn) */
    NitroPort_ShadeFrame(at, at, NULL);
    CHECK(NitroPort_ShadeList(&words, NULL) == NULL);
    NitroPort_ShadeReset();
}

int main(void)
{
    static const NitroGx3dThreadOps ops = {
        NULL, wait_worker, wake_worker, wait_producer, wake_producer, NULL
    };
    pthread_t thread;
    int synchronous;

    run_all();
    test_edge_pruning();
    test_band_ranges();
    swap();
    CHECK(!NitroPort_Gx3dEarlierSceneUnread()); /* without the thread: never */
    CHECK(NitroPort_Gx3dLeaveOut(1)==0);        /* (nor a scene left out) */
    CHECK(NitroPort_Gx3dLeaveOut(0)==1);
    synchronous = checks;
    printf("GX3D synthetic scene and raster: %d checks, %d failures\n",checks,failures);
    sem_init(&sWorkerSem, 0, 0);
    sem_init(&sProducerSem, 0, 0);
    sem_init(&sGate, 0, 0);
    NitroPort_Gx3dStartThread(&ops);
    pthread_create(&thread, NULL, geometry_thread, NULL);
    run_all();
    test_thread_behind();
    test_thread_leave_out();
    test_same_scenes_left_out();
    test_list_trimmed();
    test_list_rows();
    test_tree_lists();
    test_shadow_pieces();
    test_wall_tint();
    test_shadow_hull();
    test_shadow_hull_parts();
    test_mid_left_out_behind();
    test_earlier_scene_unread();
    test_scene_registers();
    sRunning = 0;
    wake_worker(NULL);
    pthread_join(thread, NULL);
    printf("GX3D on its own thread: %d checks, %d failures\n",checks-synchronous,failures);
    return failures?1:0;
}
static void run_all(void)
{
    test_matrices();
    test_packed_fifo();
    test_vtx_diff();
    test_triangles_and_depth();
    test_culling();
    test_shadow_triangles();
    test_tags();
    test_dim();
    test_tag_rules();
    test_tagged_whole();
    test_sprite_texel_a_pixel();
    test_soft_sprites();
    test_interpolation();
    test_interpolation_followed();
    test_interpolation_one_each();
    test_interpolation_order_shift();
    test_interpolation_tile_a_scene();
    test_interpolation_grid_turn();
    test_interpolation_swaying();
    test_interpolation_fast_model();
    test_interpolation_blended();
    test_interpolation_camera_move();
    test_triangle_strip();
    test_hidden_vertices();
    test_textures();
    test_box_test();
    test_wide_view();
    test_clear_and_status();
    test_bg0_composition();
    test_cpu_fifo_writes();
    test_light_material_and_vectors();
    test_normals_kept();
    test_texture_matrix_modes();
    test_latched_polygon_attributes();
    test_viewport_and_immediate_texture_state();
    test_stack_vec_and_result_refresh();
    test_translucency_and_scene_limits();
    test_edge_marking();
    test_shade_map();
}
