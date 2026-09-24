#include "astc_native.hpp"
#include "cpu.hpp"
#include <cmath>
#include <cstring>
namespace tc {
namespace {
constexpr uint16_t BLOCK_MODE=0x042;
constexpr uint16_t RGB_BLOCK_MODE=0x053;
constexpr uint16_t DUAL_BLOCK_MODE=0x441;
constexpr int WEIGHTS4[4]={0,21,43,64};
constexpr int WEIGHTS8[8]={0,9,18,27,37,46,55,64};
struct WeightEncoding {
  uint16_t mode;
  int bits,count;
  const int* values;
};
constexpr WeightEncoding RGBA_WEIGHTS{BLOCK_MODE,2,4,WEIGHTS4};
constexpr WeightEncoding RGB_WEIGHTS{RGB_BLOCK_MODE,3,8,WEIGHTS8};
void bits(Byte* output,int start,int count,unsigned value){
  for(int bit=0;bit<count;bit++)if(value&(1u<<bit)){
    const int position=start+bit;
    output[position/8]|=Byte(1u<<(position%8));
  }
}
unsigned getbits(const Byte* input,int start,int count){
  unsigned value=0;
  for(int bit=0;bit<count;bit++)value|=unsigned((input[(start+bit)/8]>>((start+bit)%8))&1u)<<bit;
  return value;
}
struct Infill {
  Byte indices[100][4]{};
  Byte coefficients[100][4]{};
  Byte affected[16][100]{};
  Byte influence[16][100]{};
  Byte counts[16]{};
  int size;
  explicit Infill(int footprint):size(footprint*footprint){
    const int scale=(1024+footprint/2)/(footprint-1);
    for(int row=0;row<footprint;row++)for(int column=0;column<footprint;column++){
      const int horizontal=std::min(48,(scale*column*3+32)>>6);
      const int vertical=std::min(48,(scale*row*3+32)>>6);
      const int left=std::min(2,horizontal>>4),top=std::min(2,vertical>>4);
      const int fraction_x=horizontal-left*16,fraction_y=vertical-top*16;
      const int diagonal=(fraction_x*fraction_y+8)>>4;
      const int texel=row*footprint+column;
      indices[texel][0]=Byte(top*4+left);
      indices[texel][1]=Byte((top+1)*4+left);
      indices[texel][2]=Byte(top*4+left+1);
      indices[texel][3]=Byte((top+1)*4+left+1);
      coefficients[texel][0]=Byte(16-fraction_x-fraction_y+diagonal);
      coefficients[texel][1]=Byte(fraction_y-diagonal);
      coefficients[texel][2]=Byte(fraction_x-diagonal);
      coefficients[texel][3]=Byte(diagonal);
      for(int corner=0;corner<4;corner++)if(coefficients[texel][corner]){
        const int node=indices[texel][corner],slot=counts[node]++;
        affected[node][slot]=Byte(texel);
        influence[node][slot]=coefficients[texel][corner];
      }
    }
  }
  int sum(int texel,const Byte* grid,const WeightEncoding& encoding)const{
    int result=8;
    for(int corner=0;corner<4;corner++)result+=coefficients[texel][corner]*encoding.values[grid[indices[texel][corner]]];
    return result;
  }
  int weight(int texel,const Byte* grid,const WeightEncoding& encoding)const{
    return size==16?encoding.values[grid[texel]]:sum(texel,grid,encoding)>>4;
  }
};
const Infill& infill_for(int footprint){
  static const Infill block4(4),block6(6),block8(8),block10(10);
  return footprint==4?block4:(footprint==6?block6:(footprint==8?block8:block10));
}
Pixel interpolate(const Pixel& low,const Pixel& high,int weight){
  Pixel result;
  const Byte* first=reinterpret_cast<const Byte*>(&low);
  const Byte* last=reinterpret_cast<const Byte*>(&high);
  Byte* channels=reinterpret_cast<Byte*>(&result);
  for(int channel=0;channel<4;channel++)channels[channel]=Byte((first[channel]*(64-weight)+last[channel]*weight+32)>>6);
  return result;
}
uint32_t pixel_error(const Pixel& source,const Pixel& decoded){
  const int red=int(source.r)-decoded.r,green=int(source.g)-decoded.g;
  const int blue=int(source.b)-decoded.b,alpha=int(source.a)-decoded.a;
  return uint32_t(red*red+green*green+blue*blue+alpha*alpha);
}
void best_endpoints(const Pixel* pixels,int count,Pixel& low,Pixel& high){
  float average[4]{},covariance[4][4]{};
  for(int texel=0;texel<count;texel++){
    const Byte* channels=reinterpret_cast<const Byte*>(pixels+texel);
    for(int channel=0;channel<4;channel++)average[channel]+=channels[channel];
  }
  const float inverse_count=1.0f/count;
  for(float& value:average)value*=inverse_count;
  for(int texel=0;texel<count;texel++){
    const Byte* channels=reinterpret_cast<const Byte*>(pixels+texel);
    float difference[4];
    for(int channel=0;channel<4;channel++)difference[channel]=channels[channel]-average[channel];
    for(int channel=0;channel<4;channel++)for(int other=channel;other<4;other++)
      covariance[channel][other]+=difference[channel]*difference[other];
  }
  int strongest=0;
  for(int channel=0;channel<4;channel++){
    if(covariance[channel][channel]>covariance[strongest][strongest])strongest=channel;
    for(int other=0;other<channel;other++)covariance[channel][other]=covariance[other][channel];
  }
  float axis[4]{};
  axis[strongest]=1.0f;
  for(int pass=0;pass<7;pass++){
    float next[4]{},magnitude=0;
    for(int channel=0;channel<4;channel++){
      for(int other=0;other<4;other++)next[channel]+=covariance[channel][other]*axis[other];
      magnitude=std::max(magnitude,std::abs(next[channel]));
    }
    if(magnitude<1.0e-8f)break;
    const float inverse=1.0f/magnitude;
    for(int channel=0;channel<4;channel++)axis[channel]=next[channel]*inverse;
  }
  float minimum=1.0e30f,maximum=-1.0e30f,length=0;
  for(float component:axis)length+=component*component;
  for(int texel=0;texel<count;texel++){
    const Byte* channels=reinterpret_cast<const Byte*>(pixels+texel);
    float projection=0;
    for(int channel=0;channel<4;channel++)projection+=(channels[channel]-average[channel])*axis[channel];
    minimum=std::min(minimum,projection);maximum=std::max(maximum,projection);
  }
  const float inverse_length=1.0f/length;
  Byte* first=reinterpret_cast<Byte*>(&low);
  Byte* last=reinterpret_cast<Byte*>(&high);
  for(int channel=0;channel<4;channel++){
    first[channel]=clamp8(int(std::lround(average[channel]+axis[channel]*minimum*inverse_length)));
    last[channel]=clamp8(int(std::lround(average[channel]+axis[channel]*maximum*inverse_length)));
  }
}
void initialize_grid(const Pixel* pixels,int footprint,const Pixel& low,const Pixel& high,
                     const WeightEncoding& encoding,Byte* grid){
  const int direction[4]={int(high.r)-low.r,int(high.g)-low.g,int(high.b)-low.b,int(high.a)-low.a};
  int denominator=0;
  for(int component:direction)denominator+=component*component;
  const float scale=denominator?64.0f/denominator:0.0f;
  const Byte* first=reinterpret_cast<const Byte*>(&low);
  for(int node=0;node<16;node++){
    const int column=((node%4)*(footprint-1)+1)/3,row=((node/4)*(footprint-1)+1)/3;
    const Byte* source=reinterpret_cast<const Byte*>(pixels+row*footprint+column);
    int dot=0;
    for(int channel=0;channel<4;channel++)dot+=(int(source[channel])-first[channel])*direction[channel];
    const float weight=dot*scale;
    int nearest=0;
    for(int entry=1;entry<encoding.count;entry++)
      if(std::abs(weight-encoding.values[entry])<std::abs(weight-encoding.values[nearest]))nearest=entry;
    grid[node]=Byte(nearest);
  }
}
uint32_t assign_weights(const Pixel* pixels,const Pixel& low,const Pixel& high,
                        const Infill& info,const WeightEncoding& encoding,Byte* grid){
  if(info.size==16){
    Pixel palette[8];
    for(int entry=0;entry<encoding.count;entry++)palette[entry]=interpolate(low,high,encoding.values[entry]);
    static const AstcPaletteSelector select=choose_cpu("auto").select_astc_palette;
    return select(pixels,palette,unsigned(encoding.count),grid);
  }
  Pixel palette[65];
  for(int weight=0;weight<=64;weight++)palette[weight]=interpolate(low,high,weight);
  int sums[100];
  for(int texel=0;texel<info.size;texel++)sums[texel]=info.sum(texel,grid,encoding);
  for(int node=0;node<16;node++){
    const int previous=encoding.values[grid[node]];
    int best_entry=grid[node];
    uint32_t best=UINT32_MAX;
    for(int entry=0;entry<encoding.count;entry++){
      const int delta=encoding.values[entry]-previous;
      uint32_t error=0;
      for(int slot=0;slot<info.counts[node];slot++){
        const int texel=info.affected[node][slot];
        const int weight=(sums[texel]+info.influence[node][slot]*delta)>>4;
        error+=pixel_error(pixels[texel],palette[weight]);
      }
      if(error<best){best=error;best_entry=entry;}
    }
    grid[node]=Byte(best_entry);
    const int delta=encoding.values[best_entry]-previous;
    for(int slot=0;slot<info.counts[node];slot++)sums[info.affected[node][slot]]+=info.influence[node][slot]*delta;
  }
  uint32_t error=0;
  for(int texel=0;texel<info.size;texel++)error+=pixel_error(pixels[texel],palette[sums[texel]>>4]);
  return error;
}
void refine_endpoints(const Pixel* pixels,const Infill& info,const WeightEncoding& encoding,
                      const Byte* grid,Pixel& low,Pixel& high){
  int weight_sum=0,weight_squared_sum=0,color_sum[4]{},weighted_sum[4]{};
  for(int texel=0;texel<info.size;texel++){
    const int weight=info.weight(texel,grid,encoding);
    weight_sum+=weight;weight_squared_sum+=weight*weight;
    const Byte* channels=reinterpret_cast<const Byte*>(pixels+texel);
    for(int channel=0;channel<4;channel++){
      color_sum[channel]+=channels[channel];weighted_sum[channel]+=channels[channel]*weight;
    }
  }
  const float first_squared=float(info.size*4096-128*weight_sum+weight_squared_sum);
  const float cross=float(64*weight_sum-weight_squared_sum),last_squared=float(weight_squared_sum);
  const float determinant=first_squared*last_squared-cross*cross;
  if(determinant<=0.0f)return;
  const float inverse=1.0f/determinant;
  Byte* first=reinterpret_cast<Byte*>(&low);
  Byte* last=reinterpret_cast<Byte*>(&high);
  for(int channel=0;channel<4;channel++){
    const float first_sum=float(64*color_sum[channel]-weighted_sum[channel])*64.0f;
    const float last_sum=float(weighted_sum[channel])*64.0f;
    float first_value=(first_sum*last_squared-last_sum*cross)*inverse;
    float last_value=(last_sum*first_squared-first_sum*cross)*inverse;
    if(first_value<0.0f||first_value>255.0f){
      first_value=std::clamp(first_value,0.0f,255.0f);
      if(last_squared>0.0f)last_value=(last_sum-first_value*cross)/last_squared;
    }
    if(last_value<0.0f||last_value>255.0f){
      last_value=std::clamp(last_value,0.0f,255.0f);
      if(first_squared>0.0f)first_value=(first_sum-last_value*cross)/first_squared;
    }
    first[channel]=clamp8(int(std::lround(first_value)));
    last[channel]=clamp8(int(std::lround(last_value)));
  }
}
void order_endpoints(Pixel& low,Pixel& high,Byte* grid,const WeightEncoding& encoding){
  if(int(low.r)+low.g+low.b>int(high.r)+high.g+high.b){
    std::swap(low,high);
    for(int node=0;node<16;node++)grid[node]=Byte(encoding.count-1-grid[node]);
  }
}
void pack_block(const Pixel& low,const Pixel& high,bool opaque,const Byte* grid,
                const WeightEncoding& encoding,Byte* output){
  std::memset(output,0,16);
  bits(output,0,11,encoding.mode);
  bits(output,13,4,opaque?8:12);
  const Byte* first=reinterpret_cast<const Byte*>(&low);
  const Byte* last=reinterpret_cast<const Byte*>(&high);
  for(int channel=0;channel<(opaque?3:4);channel++){
    bits(output,17+channel*16,8,first[channel]);
    bits(output,25+channel*16,8,last[channel]);
  }
  for(int node=0;node<16;node++)for(int bit=0;bit<encoding.bits;bit++){
    const int position=127-node*encoding.bits-bit;
    if(grid[node]&(1u<<bit))output[position/8]|=Byte(1u<<(position%8));
  }
}
void try_dual_plane(const Pixel* pixels,bool opaque,int component,Pixel low,Pixel high,
                    uint32_t& best_error,Byte* output){
  Byte* first=reinterpret_cast<Byte*>(&low);
  Byte* last=reinterpret_cast<Byte*>(&high);
  first[component]=255;last[component]=0;
  for(int texel=0;texel<16;texel++){
    const Byte value=reinterpret_cast<const Byte*>(pixels+texel)[component];
    first[component]=std::min(first[component],value);
    last[component]=std::max(last[component],value);
  }
  if(first[component]==last[component])return;
  Byte grid[16]{};
  for(int pass=0;pass<3;pass++){
    unsigned sums[2][4]{},primary_counts[2]{},secondary_counts[2]{};
    uint32_t error=0;
    for(int texel=0;texel<16;texel++){
      const Byte* source=reinterpret_cast<const Byte*>(pixels+texel);
      unsigned primary_error[2]{},secondary_error[2]{};
      for(int channel=0;channel<4;channel++){
        const int first_difference=int(source[channel])-first[channel];
        const int last_difference=int(source[channel])-last[channel];
        unsigned* errors=channel==component?secondary_error:primary_error;
        errors[0]+=unsigned(first_difference*first_difference);
        errors[1]+=unsigned(last_difference*last_difference);
      }
      const unsigned primary=primary_error[1]<primary_error[0];
      const unsigned secondary=secondary_error[1]<secondary_error[0];
      grid[texel]=Byte(primary|(secondary<<1));
      error+=primary_error[primary]+secondary_error[secondary];
      primary_counts[primary]++;secondary_counts[secondary]++;
      for(int channel=0;channel<4;channel++)
        sums[channel==component?secondary:primary][channel]+=source[channel];
    }
    if(error<best_error){
      best_error=error;
      Pixel ordered_low=low,ordered_high=high;
      Byte ordered_grid[16];std::copy_n(grid,16,ordered_grid);
      order_endpoints(ordered_low,ordered_high,ordered_grid,RGBA_WEIGHTS);
      pack_block(ordered_low,ordered_high,opaque,ordered_grid,RGBA_WEIGHTS,output);
      output[0]=Byte(DUAL_BLOCK_MODE);
      output[1]=Byte((output[1]&0xf8u)|(DUAL_BLOCK_MODE>>8));
      bits(output,94,2,unsigned(component));
    }
    if(!error)break;
    for(int channel=0;channel<4;channel++){
      const unsigned* counts=channel==component?secondary_counts:primary_counts;
      if(counts[0])first[channel]=Byte((sums[0][channel]+counts[0]/2)/counts[0]);
      if(counts[1])last[channel]=Byte((sums[1][channel]+counts[1]/2)/counts[1]);
    }
  }
}
}
void native_astc_encode_block(const Pixel* pixels,int footprint,Quality quality,Byte output[16]){
  if(footprint!=4&&footprint!=6&&footprint!=8&&footprint!=10)throw Error("native ASTC unsupported footprint");
  bool opaque=true,constant=true;
  for(int texel=0;texel<footprint*footprint;texel++){
    opaque&=pixels[texel].a==255;
    constant&=std::memcmp(pixels+texel,pixels,sizeof(Pixel))==0;
  }
  const WeightEncoding& encoding=opaque?RGB_WEIGHTS:RGBA_WEIGHTS;
  if(constant){
    const Byte grid[16]{};
    pack_block(pixels[0],pixels[0],opaque,grid,encoding,output);
    return;
  }
  const Infill& info=infill_for(footprint);
  Pixel low{},high{};
  best_endpoints(pixels,info.size,low,high);
  Byte grid[16]{};
  if(footprint!=4)initialize_grid(pixels,footprint,low,high,encoding,grid);
  order_endpoints(low,high,grid,encoding);
  Pixel best_low=low,best_high=high;
  Byte best_grid[16]{};
  uint32_t best_error=UINT32_MAX;
  const int passes=quality==Quality::Fast?0:(quality==Quality::Balanced?2:4);
  for(int pass=0;pass<=passes;pass++){
    const uint32_t error=assign_weights(pixels,low,high,info,encoding,grid);
    if(error>=best_error)break;
    best_error=error;best_low=low;best_high=high;std::copy_n(grid,16,best_grid);
    if(!error||pass==passes)break;
    refine_endpoints(pixels,info,encoding,grid,low,high);
    if(opaque){low.a=255;high.a=255;}
    order_endpoints(low,high,grid,encoding);
  }
  pack_block(best_low,best_high,opaque,best_grid,encoding,output);
  if(footprint==4&&quality!=Quality::Fast&&best_error>1024){
    /*
    uint32_t residual[4]{};
    Byte minimum[4]={255,255,255,255},maximum[4]{};
    for(int texel=0;texel<16;texel++){
      const Pixel decoded=interpolate(best_low,best_high,encoding.values[best_grid[texel]]);
      const Byte* source=reinterpret_cast<const Byte*>(pixels+texel);
      const Byte* reconstructed=reinterpret_cast<const Byte*>(&decoded);
      for(int channel=0;channel<4;channel++){
        const int difference=int(source[channel])-reconstructed[channel];
        residual[channel]+=uint32_t(difference*difference);
        minimum[channel]=std::min(minimum[channel],source[channel]);
        maximum[channel]=std::max(maximum[channel],source[channel]);
      }
    }
    int component=-1;
    for(int channel=0;channel<3;channel++)if(minimum[channel]!=maximum[channel]){
      if(component<0||residual[channel]>residual[component])component=channel;
    }
    if(component>=0)try_dual_plane(pixels,opaque,component,best_low,best_high,best_error,output);
    */
    Byte alpha_min=255,alpha_max=0;
    for(int texel=0;texel<16;texel++){
      const Byte* source=reinterpret_cast<const Byte*>(pixels+texel);
      alpha_min=std::min(alpha_min,source[3]);
      alpha_max=std::max(alpha_max,source[3]);
    }
    if(!opaque&&alpha_min!=alpha_max&&best_error)
      try_dual_plane(pixels,false,3,best_low,best_high,best_error,output);
  }
}
bool native_astc_transcode_bc1_opaque(const Byte bc1[8],Byte astc[16]){
  const uint16_t first=u16(bc1),last=u16(bc1+2);
  if(first<=last)return false;
  auto expand=[](uint16_t color)->Pixel{
    const int red=(color>>11)&31,green=(color>>5)&63,blue=color&31;
    return {Byte((red<<3)|(red>>2)),Byte((green<<2)|(green>>4)),Byte((blue<<3)|(blue>>2)),255};
  };
  Pixel low=expand(first),high=expand(last);
  const uint32_t selectors=u32(bc1+4);
  constexpr Byte mapping[4]={0,3,1,2};
  Byte grid[16];
  for(int texel=0;texel<16;texel++)grid[texel]=mapping[(selectors>>(2*texel))&3u];
  order_endpoints(low,high,grid,RGBA_WEIGHTS);
  pack_block(low,high,true,grid,RGBA_WEIGHTS,astc);
  return true;
}
bool native_astc_decode_block(const Byte input[16],int footprint,Pixel* pixels){
  if(footprint!=4&&footprint!=6&&footprint!=8&&footprint!=10)return false;
  if(input[0]==0xfc&&input[1]==0xfd&&std::memcmp(input+2,"\xff\xff\xff\xff\xff\xff",6)==0){
    const Pixel color{Byte((u16(input+8)+128)/257),Byte((u16(input+10)+128)/257),
                      Byte((u16(input+12)+128)/257),Byte((u16(input+14)+128)/257)};
    std::fill_n(pixels,footprint*footprint,color);return true;
  }
  const unsigned mode=getbits(input,0,11),cem=getbits(input,13,4);
  if((mode!=BLOCK_MODE&&mode!=RGB_BLOCK_MODE&&mode!=DUAL_BLOCK_MODE)||getbits(input,11,2)!=0)return false;
  if(mode==DUAL_BLOCK_MODE&&footprint!=4)return false;
  if((cem!=8&&cem!=12)||(mode==RGB_BLOCK_MODE&&cem!=8))return false;
  const WeightEncoding& encoding=mode==RGB_BLOCK_MODE?RGB_WEIGHTS:RGBA_WEIGHTS;
  Pixel low{0,0,0,255},high{0,0,0,255};
  Byte* first=reinterpret_cast<Byte*>(&low);
  Byte* last=reinterpret_cast<Byte*>(&high);
  for(int channel=0;channel<(cem==8?3:4);channel++){
    first[channel]=Byte(getbits(input,17+channel*16,8));
    last[channel]=Byte(getbits(input,25+channel*16,8));
  }
  if(int(low.r)+low.g+low.b>int(high.r)+high.g+high.b)return false;
  Byte grid[16]{};
  for(int node=0;node<16;node++)for(int bit=0;bit<encoding.bits;bit++){
    const int position=127-node*encoding.bits-bit;
    grid[node]|=Byte(((input[position/8]>>(position%8))&1u)<<bit);
  }
  if(mode==DUAL_BLOCK_MODE){
    const unsigned component=getbits(input,94,2);
    for(int texel=0;texel<16;texel++){
      pixels[texel]=(grid[texel]&1)?high:low;
      reinterpret_cast<Byte*>(pixels+texel)[component]=(grid[texel]&2)?last[component]:first[component];
    }
    return true;
  }
  const Infill& info=infill_for(footprint);
  for(int texel=0;texel<info.size;texel++)pixels[texel]=interpolate(low,high,info.weight(texel,grid,encoding));
  return true;
}
}
