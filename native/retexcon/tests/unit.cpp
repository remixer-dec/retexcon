#include "dds.hpp"
#include "etc.hpp"
#include "astc.hpp"
#include "astc_native.hpp"
#include "cpu.hpp"
#include <array>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <random>
using namespace rtc;
#define CHECK(x) do{if(!(x)){std::cerr<<"check failed at "<<__LINE__<<": "<<#x<<"\n";return 1;}}while(0)
int main(){
  {
    // BC1: red, green in four-color mode, transparent selector in three-color mode.
    Byte b[8]={0x00,0xf8,0xe0,0x07,0xe4,0xe4,0xe4,0xe4};
    Pixel p[16];decode_bc_color_scalar(b,p,false);
    CHECK(p[0].r==255&&p[0].g==0&&p[0].a==255);
    CHECK(p[1].g==255&&p[1].r==0);
    b[0]=0xe0;b[1]=0x07;b[2]=0x00;b[3]=0xf8;
    b[4]=0xff;
    decode_bc_color_scalar(b,p,false);
    for(int i=0;i<4;i++)CHECK(p[i].a==0);
    decode_bc_color_scalar(b,p,true);
    for(int i=0;i<4;i++)CHECK(p[i].a==255);
  }
  {
    Pixel p[16];Byte b[8]={0x88,0x88,0x88,0,0,0,0,0};
    decode_etc(b,false,p);CHECK(p[0].r==138&&p[0].a==255);
    b[0]=b[1]=b[2]=0x80;b[3]=2;
    decode_etc(b,false,p);CHECK(p[0].r==134);
    b[3]=0;b[4]=0x80;b[5]=1;
    decode_etc(b,true,p);
    CHECK(p[0].a==0 && p[15].a==0 && p[1].a==255);
  }
  std::mt19937 rng(12345);
  {
    auto auto_cpu=choose_cpu("auto");
    auto scalar=choose_cpu("scalar");
    for(int j=0;j<1000;j++){
      Byte b[8];for(auto& v:b)v=Byte(rng()%256);
      Pixel expected[16],got[16];
      for(bool four:{false,true}){
        scalar.decode_color(b,expected,four);auto_cpu.decode_color(b,got,four);
        CHECK(std::memcmp(expected,got,sizeof(expected))==0);
      }
    }
  }
  for(int iter=0;iter<100;iter++){
    Pixel src[16];
    for(int i=0;i<16;i++)src[i]={Byte(rng()%256),Byte(rng()%256),Byte(rng()%256),Byte(rng()%256)};
    for(Quality q:{Quality::Fast,Quality::Balanced,Quality::Best}){
      Byte out[8];Pixel decoded[16];
      encode_etc2a1(src,q,out);
      decode_etc(out,true,decoded);
      for(int i=0;i<16;i++)CHECK(decoded[i].a==(src[i].a<128?0:255));
      encode_etc1(src,q,out);decode_etc(out,false,decoded);
      for(int i=0;i<16;i++)CHECK(decoded[i].a==255);
    }
  }
  {
    Pixel input[16];for(auto& p:input)p={10,50,100,200};
    AstcShared shared(Quality::Fast,4);AstcWorker astc(shared);Byte encoded[16];Pixel decoded[16];
    astc_encode_tile(astc,input,4,4,4,encoded,sizeof(encoded));
    astc_decode_block(&astc,encoded,4,decoded); // Arm backend decode needs input context; see below.
#ifndef RETEXCON_ARM_ASTC
    for(const auto& p:decoded)CHECK(p.r==10&&p.g==50&&p.b==100&&p.a==200);
#endif
  }
  {
    // Native fitted ASTC blocks are no longer void-extent/flat blocks. Exercise
    // all footprints and exact source-alpha endpoint preservation on gradients.
    // Any registered block mode may win (0x042/0x053/0x052/0x441); the encoder
    // keeps the smallest-error candidate.
    for(int footprint:{4,6,8,10})for(Quality quality:{Quality::Fast,Quality::Balanced,Quality::Best}){
      Pixel input[100]{},decoded[100]{};
      for(int y=0;y<footprint;y++)for(int x=0;x<footprint;x++){
        input[y*footprint+x]={Byte(x*255/(footprint-1)),Byte(y*255/(footprint-1)),
                               Byte((x+y)*127/(footprint-1)),Byte(40+y*180/(footprint-1))};
      }
      Byte out[16]{};native_astc_encode_block(input,footprint,quality,out);
      const unsigned mode=out[0]|((out[1]&7)<<8);
      CHECK(mode==0x042||mode==0x053||mode==0x052||mode==0x441||mode==0x79d||mode==0x72d);
      CHECK(native_astc_decode_block(out,footprint,decoded));
      CHECK(decoded[0].r!=decoded[footprint-1].r || decoded[0].g!=decoded[(footprint-1)*footprint].g);
      CHECK(decoded[0].a!=decoded[(footprint-1)*footprint].a);
      double squared=0;
      for(int texel=0;texel<footprint*footprint;texel++){
        const Byte* source=reinterpret_cast<const Byte*>(input+texel);
        const Byte* result=reinterpret_cast<const Byte*>(decoded+texel);
        for(int channel=0;channel<4;channel++){
          const int difference=int(source[channel])-result[channel];
          squared+=double(difference*difference);
        }
      }
      const double per_value=squared/(footprint*footprint*4);
      if(quality==Quality::Fast)CHECK(per_value<3200.0);
      else CHECK(per_value<1600.0); // 2P modes must keep the fitted block tight
    }
    // Direct BC1 four-color transfer keeps endpoints, alpha, and per-pixel
    // colors to within ASTC's 2-bit weight unquantization rounding.
    for(int i=0;i<300;i++){
      Byte bc[8]{};uint16_t x=uint16_t(rng()%65536),y=uint16_t(rng()%65536);
      if(x==y)continue;
      if(x<y)std::swap(x,y);
      bc[0]=Byte(x);bc[1]=Byte(x>>8);bc[2]=Byte(y);bc[3]=Byte(y>>8);
      for(int b=4;b<8;b++)bc[b]=Byte(rng());
      Pixel expected[16]{},decoded[16]{};Byte out[16]{};
      decode_bc_color_scalar(bc,expected,false);
      CHECK(native_astc_transcode_bc1_opaque(bc,out));
      CHECK(native_astc_decode_block(out,4,decoded));
      BlockError scored{};
      CHECK(native_astc_block_error(expected,4,out,&scored));
      CHECK(scored.rgb+scored.alpha==scored.rgba);
      CHECK(scored.alpha==0); // opaque transcode keeps 255 alpha
      CHECK(scored.rgb<=144); // 16 texels x 3 channels x max 3 counts squared
      // The CEM12 form of the same block must decode to identical RGB and 255
      // alpha: RGB4/CEM8 is a representation change, not a quality change.
      Byte out12[16]{};Pixel decoded12[16]{};
      CHECK(native_astc_transcode_bc_color_alpha(bc,false,-1,out12));
      CHECK(native_astc_decode_block(out12,4,decoded12));
      for(int px=0;px<16;px++)
        CHECK(decoded[px].r==decoded12[px].r&&decoded[px].g==decoded12[px].g&&
              decoded[px].b==decoded12[px].b&&decoded[px].a==255);
      for(int px=0;px<16;px++){
        CHECK(abs(int(expected[px].r)-int(decoded[px].r))<=3);
        CHECK(abs(int(expected[px].g)-int(decoded[px].g))<=3);
        CHECK(abs(int(expected[px].b)-int(decoded[px].b))<=3);
        CHECK(decoded[px].a==255);
      }
    }
    Byte transparent[8]={0,0,0xff,0xff,0,0,0,0};Byte out[16]{};
    CHECK(!native_astc_transcode_bc1_opaque(transparent,out));
  }
  {
    // Transcode-mode search-free pack: constant blocks stay exact, every other
    // block decodes with bounded error, opaque stays opaque and a cut-out block
    // keeps more than one alpha level (it is never flattened to an average).
    Pixel constant[16];for(auto& p:constant)p={12,200,64,255};
    Byte out[16]{};Pixel decoded[16]{};
    native_astc_transcode_pixels(constant,4,out);
    CHECK(native_astc_decode_block(out,4,decoded));
    for(const auto& p:decoded)CHECK(p.r==12&&p.g==200&&p.b==64&&p.a==255);

    Pixel alpha_constant[16];for(auto& p:alpha_constant)p={30,40,50,128};
    native_astc_transcode_pixels(alpha_constant,4,out);
    CHECK(native_astc_decode_block(out,4,decoded));
    for(const auto& p:decoded)CHECK(p.r==30&&p.g==40&&p.b==50&&p.a==128);

    for(int iter=0;iter<200;iter++){
      Pixel input[16];
      for(int i=0;i<16;i++)input[i]={Byte(rng()%256),Byte(rng()%256),Byte(rng()%256),Byte(rng()%256)};
      native_astc_transcode_pixels(input,4,out);
      CHECK(native_astc_decode_block(out,4,decoded));
      double squared=0;
      for(int texel=0;texel<16;texel++){
        const Byte* source=reinterpret_cast<const Byte*>(input+texel);
        const Byte* result=reinterpret_cast<const Byte*>(decoded+texel);
        for(int channel=0;channel<4;channel++){
          const int difference=int(source[channel])-result[channel];
          squared+=double(difference*difference);
        }
      }
      CHECK(squared/64.0<20000.0);
    }

    Pixel opaque[16];
    for(int i=0;i<16;i++)opaque[i]={Byte(i*17),Byte(255-i*11),Byte(i*7),255};
    native_astc_transcode_pixels(opaque,4,out);
    CHECK(native_astc_decode_block(out,4,decoded));
    for(const auto& p:decoded)CHECK(p.a==255);

    Pixel cutout[16];
    for(int i=0;i<16;i++)cutout[i]={Byte(30+i*10),200,60,Byte((i%2)?255:0)};
    native_astc_transcode_pixels(cutout,4,out);
    CHECK(native_astc_decode_block(out,4,decoded));
    Byte amin=255,amax=0;for(const auto& p:decoded){amin=std::min(amin,p.a);amax=std::max(amax,p.a);}
    CHECK(amax-amin>64);
  }
  std::cout<<"unit tests passed\n";
}
