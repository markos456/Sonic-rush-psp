#include <stdio.h>
#include <stdint.h>
#include "dsconfig.h"
typedef struct { unsigned Buttons; unsigned char Lx, Ly; } SceCtrlData;
static DsConfig cfg;
static void build_input(unsigned b, const SceCtrlData *pad, uint16_t *keys, uint16_t *ext, int *pen, int *px, int *py, unsigned phase) {
    unsigned k = 0;
    if (b & cfg.v[CFG_MAP_A]) k |= 1u << 0;
    if (b & cfg.v[CFG_MAP_B]) k |= 1u << 1;
    if (b & cfg.v[CFG_MAP_SELECT]) k |= 1u << 2;
    if (b & cfg.v[CFG_MAP_START]) k |= 1u << 3;
    if (b & cfg.v[CFG_MAP_RIGHT]) k |= 1u << 4;
    if (b & cfg.v[CFG_MAP_LEFT]) k |= 1u << 5;
    if (b & cfg.v[CFG_MAP_UP]) k |= 1u << 6;
    if (b & cfg.v[CFG_MAP_DOWN]) k |= 1u << 7;
    if (b & cfg.v[CFG_MAP_R]) k |= 1u << 8;
    if (b & cfg.v[CFG_MAP_L]) k |= 1u << 9;
    int xd = (b & cfg.v[CFG_MAP_X]) != 0, yd = (b & cfg.v[CFG_MAP_Y]) != 0;
    *ext = (uint16_t)(0x7F & ~(xd ? 1 : 0) & ~(yd ? 2 : 0));
    *pen = 0; *px = 0; *py = 0;
    int ax = (int)pad->Lx - 128, ay = (int)pad->Ly - 128;
    int dz = cfg.v[CFG_ANALOG_DEAD] * 128 / 100;
    int sens = cfg.v[CFG_ANALOG_SENS];
    int mode = cfg.v[CFG_ANALOG_MODE];
    if (mode == 1) {                              // analog stick acts as the D-pad
        int sx = ax * sens / 100, sy = ay * sens / 100;
        if (sx > dz) k |= 1u << 4; else if (sx < -dz) k |= 1u << 5;
        if (sy > dz) k |= 1u << 7; else if (sy < -dz) k |= 1u << 6;
    } else if (mode == 0 && xd) {                 // hold the DS-X button: the stick moves the touch pointer
        if (ax < -dz || ax > dz || ay < -dz || ay > dz) {
            int tx = 128 + ax * 2 * sens / 100; if (tx < 0) tx = 0; if (tx > 255) tx = 255;
            int ty = 96 + ay * 2 * sens / 100;  if (ty < 0) ty = 0; if (ty > 191) ty = 191;
            *pen = 1; *px = tx; *py = ty;
        }
    }
    // v6.48 Turbo: while the DS button is held it is released on every second emulated frame (autofire at half the frame rate)
    if ((phase & 1) && cfg.v[CFG_TURBO_A]) k &= ~(1u << 0);
    if ((phase & 1) && cfg.v[CFG_TURBO_B]) k &= ~(1u << 1);
    *keys = (uint16_t)k;
}

#define PSP_CTRL_SELECT 1
#define PSP_CTRL_START 8
#define PSP_CTRL_UP 0x10
#define PSP_CTRL_RIGHT 0x20
#define PSP_CTRL_DOWN 0x40
#define PSP_CTRL_LEFT 0x80
#define PSP_CTRL_LTRIGGER 0x100
#define PSP_CTRL_RTRIGGER 0x200
#define PSP_CTRL_TRIANGLE 0x1000
#define PSP_CTRL_CIRCLE 0x2000
#define PSP_CTRL_CROSS 0x4000
#define PSP_CTRL_SQUARE 0x8000
int main(void){
  dscfg_defaults(&cfg); int bad=0;
  const unsigned all[12]={0x4000,0x2000,0x1000,0x8000,0x100,0x200,8,1,0x10,0x20,0x40,0x80};
  for(unsigned m=0;m<4096;m++){
    unsigned b=0; for(int i=0;i<12;i++) if(m>>i&1) b|=all[i];
    SceCtrlData p={b,128,128};
    // reference = v6.47 code
    uint16_t k=0;
    if(b&PSP_CTRL_CROSS)k|=1u<<0; if(b&PSP_CTRL_CIRCLE)k|=1u<<1; if(b&PSP_CTRL_SELECT)k|=1u<<2; if(b&PSP_CTRL_START)k|=1u<<3;
    if(b&PSP_CTRL_RIGHT)k|=1u<<4; if(b&PSP_CTRL_LEFT)k|=1u<<5; if(b&PSP_CTRL_UP)k|=1u<<6; if(b&PSP_CTRL_DOWN)k|=1u<<7;
    if(b&PSP_CTRL_RTRIGGER)k|=1u<<8; if(b&PSP_CTRL_LTRIGGER)k|=1u<<9;
    uint16_t ref_ext=(uint16_t)(0x7F & ~((b&PSP_CTRL_TRIANGLE)?1:0) & ~((b&PSP_CTRL_SQUARE)?2:0));
    uint16_t kk,ee; int pen,px,py; build_input(b,&p,&kk,&ee,&pen,&px,&py,0);
    if(kk!=k||ee!=ref_ext||pen){bad++; if(bad<5)printf("mismatch %03x keys %04x/%04x ext %02x/%02x pen %d\n",m,kk,k,ee,ref_ext,pen);}
  }
  // touch: Triangle + stick right/down like v6.47 (default sens 100, deadzone 25% = 32)
  SceCtrlData p={0x1000,128+100,128-60}; uint16_t kk,ee; int pen,px,py; build_input(p.Buttons,&p,&kk,&ee,&pen,&px,&py,0);
  int ax=100,ay=-60; int tx=128+ax*2; if(tx>255)tx=255; int ty=96+ay*2; if(ty<0)ty=0;
  if(!(pen&&px==tx&&py==ty)){bad++;printf("touch mismatch %d %d,%d vs %d,%d\n",pen,px,py,tx,ty);}
  SceCtrlData q={0x1000,128+20,128}; build_input(q.Buttons,&q,&kk,&ee,&pen,&px,&py,0); if(pen){bad++;printf("deadzone: pen should be up\n");}
  // remap: DS A on SQUARE, DS Y on CROSS
  cfg.v[CFG_MAP_A]=0x8000; cfg.v[CFG_MAP_Y]=0x4000; SceCtrlData r={0x8000,128,128}; build_input(r.Buttons,&r,&kk,&ee,&pen,&px,&py,0);
  if(!(kk&1)||(ee&2)==0) {} // A pressed, Y not
  if(!(kk&1)||!(ee&2)){bad++;printf("remap A failed\n");}
  SceCtrlData r2={0x4000,128,128}; build_input(r2.Buttons,&r2,&kk,&ee,&pen,&px,&py,0); if((kk&1)||(ee&2)){bad++;printf("remap Y failed kk=%x ee=%x\n",kk,ee);}
  // analog as dpad
  dscfg_defaults(&cfg); cfg.v[CFG_ANALOG_MODE]=1; SceCtrlData a={0,255,128}; build_input(0,&a,&kk,&ee,&pen,&px,&py,0); if(!(kk&(1<<4))){bad++;printf("analog right failed\n");}
  cfg.v[CFG_ANALOG_MODE]=2; build_input(0x1000,&a,&kk,&ee,&pen,&px,&py,0); if(pen||(kk&(1<<4))){bad++;printf("analog off failed\n");}
  // turbo: A held -> released on odd phases only
  dscfg_defaults(&cfg); cfg.v[CFG_TURBO_A]=1; SceCtrlData ta={0x4000,128,128}; uint16_t k0,k1; build_input(0x4000,&ta,&k0,&ee,&pen,&px,&py,0); build_input(0x4000,&ta,&k1,&ee,&pen,&px,&py,1);
  if(!(k0&1)||(k1&1)){bad++;printf("turbo A phases wrong %x %x\n",k0,k1);}
  cfg.v[CFG_TURBO_A]=0; build_input(0x4000,&ta,&k1,&ee,&pen,&px,&py,1); if(!(k1&1)){bad++;printf("turbo off must not touch A\n");}
  printf(bad?"input_test: %d FAILED\n":"input_test: PASS (4096 default-map combos identical to v6.47)\n",bad); return bad!=0;
}
