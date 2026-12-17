#include "FrameGen/DlssgPascalCandidate.h"
#include <cstdio>
using namespace TheosRenderPipeline::DlssgPascal;
template<class T>static void Put(std::vector<unsigned char>& b,size_t at,T v){memcpy(b.data()+at,&v,sizeof(v));}
static void Append(std::vector<unsigned char>& b,unsigned v){auto at=b.size();b.resize(at+4);Put(b,at,v);}
static std::vector<unsigned char> Elf(unsigned id) {
 auto expected=ExpectedAbi(id);std::string names(1,'\0');std::vector<std::vector<unsigned char>> infos;std::vector<unsigned> nameOffsets;
 for(auto& [name,e]:expected) {
  nameOffsets.push_back(static_cast<unsigned>(names.size()));names+=".nv.info."+name;names+='\0';std::vector<unsigned char> info;
  Append(info,0x1903u|(e.parameterBytes<<16));
  for(unsigned i=0;i<e.parameters.size();++i) {Append(info,0x000c1704u);Append(info,0u);Append(info,i|(e.parameters[i][0]<<16));Append(info,e.parameters[i][1]<<18);}
  infos.push_back(info);
 }
 const auto count=static_cast<unsigned>(infos.size()+1);size_t namesAt=64+count*64,total=namesAt+names.size();for(auto& info:infos)total+=info.size();
 std::vector<unsigned char> b(total);memcpy(b.data(),"\x7f" "ELF\x02\x01",6);Put(b,18,(unsigned short)190);Put(b,40,64ull);Put(b,48,61u);Put(b,58,(unsigned short)64);Put(b,60,(unsigned short)count);Put(b,62,(unsigned short)0);
 Put(b,64+24,(unsigned long long)namesAt);Put(b,64+32,(unsigned long long)names.size());memcpy(b.data()+namesAt,names.data(),names.size());size_t cursor=namesAt+names.size();
 for(unsigned i=0;i<infos.size();++i) {auto row=128+i*64;Put(b,row,nameOffsets[i]);Put(b,row+24,(unsigned long long)cursor);Put(b,row+32,(unsigned long long)infos[i].size());memcpy(b.data()+cursor,infos[i].data(),infos[i].size());cursor+=infos[i].size();}return b;
}
int main() {
 try {
 std::vector<unsigned char> b(48);memcpy(b.data(),"TRPDG2\0\0",8);Put(b,8,71u);Put(b,12,1u);for(unsigned i=0;i<32;++i)b[16+i]=static_cast<unsigned char>(std::stoul(std::string(kProviderSha.substr(2*i,2)),nullptr,16));
 for(unsigned i=0;i<71;++i){auto blob=Elf(i);Append(b,static_cast<unsigned>(blob.size()));auto hash=Sha256(blob);b.insert(b.end(),hash.begin(),hash.end());b.insert(b.end(),blob.begin(),blob.end());}
 unsigned rule[]={0,1920,1080,1,1,1,32,1,1,1,1,1,32,1,1,0,0,144,0,0};for(auto v:rule)Append(b,v);
 auto c=ReadCandidate(b);if(c.rules.size()!=1) return 1;
 if(!MatchRule(c,0,1920,1080,{1,1,1},{32,1,1},0,144))return 6;
 if(MatchRule(c,0,1920,1080,{2,1,1},{32,1,1},0,144)||MatchRule(c,0,1920,1080,{1,1,1},{16,2,1},0,144)||MatchRule(c,0,2560,1440,{1,1,1},{32,1,1},0,144)||MatchRule(c,0,1920,1080,{1,1,1},{32,1,1},1,144)||MatchRule(c,0,1920,1080,{1,1,1},{32,1,1},0,148))return 7;
 auto reject=[&](std::vector<unsigned char> bad){try{ReadCandidate(bad);}catch(const std::exception&){return;}throw std::runtime_error("bad pack accepted");};
 for(auto at:{0u,8u,16u,52u,90u}){auto bad=b;bad[at]^=1;reject(bad);}
 for(auto length:{0u,47u,100u,static_cast<unsigned>(b.size()-1)})reject({b.begin(),b.begin()+length});
 auto bad=b;bad.push_back(0);reject(bad);
 bad=b;Put(bad,bad.size()-32,2048u);reject(bad); // replacement block exceeds hardware bound
 bad=b;Put(bad,bad.size()-12,148u);reject(bad); // argument ABI
 // Production x3/x4 use the separately qualified temporal-final entry.
 for (unsigned width : {1920u,2560u}) {
     const unsigned height = width == 1920 ? 1080 : 1440;
     const unsigned gx = width == 1920 ? 60 : 80, gy = height == 1080 ? 34 : 45;
     auto temporal=b;
     temporal.resize(temporal.size()-sizeof(rule));
     for (unsigned v : {70u,width,height,gx,gy,1u,324u,1u,1u,gx,gy,1u,324u,1u,1u,0u,0u,144u,0u,0u})
         Append(temporal,v);
     const auto parsed=ReadCandidate(temporal);
     if (!MatchRule(parsed,70,width,height,{gx,gy,1},{324,1,1},0,144) ||
         MatchRule(parsed,46,width,height,{gx,gy,1},{324,1,1},0,144)) return 8;
     for (auto field : {0u,3u,6u,9u,12u,15u,16u,17u}) {
         auto altered=temporal;
         Put(altered,altered.size()-sizeof(rule)+field*4,field == 12 ? 256u : 999u);
         reject(altered);
     }
 }
 for (unsigned count=0;count<=5;++count) {
     if (AdmitsCount(count,false)!=(count==1) ||
         AdmitsCount(count,true)!=(count>=1 && count<=3)) return 9;
     for(unsigned previous=0;previous<=3;++previous)
         if(PrimeGroup(false,previous,count)!=(previous!=count) || !PrimeGroup(true,previous,count)) return 10;
 }
 auto e=c.entries[0].begin()->second;e.required={64,1,1};try{Bounds(e,{32,1,1},0);return 2;}catch(const std::exception&){}
 e.required={};e.maximum={16,1,1};try{Bounds(e,{32,1,1},0);return 3;}catch(const std::exception&){}
 e.maximum={};e.shared=49152;try{Bounds(e,{32,1,1},1);return 4;}catch(const std::exception&){}
 auto elf=Elf(0);Put(elf,48,89u);try{Inspect(elf);return 5;}catch(const std::exception&){}
 std::puts("PASS candidate hashes, truncation, ABI, architecture, launch and shared bounds");return 0;
 } catch(const std::exception& e){std::fprintf(stderr,"FAIL %s\n",e.what());return 1;}
}
