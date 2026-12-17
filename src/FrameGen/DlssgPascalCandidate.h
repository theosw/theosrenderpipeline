#pragma once
#include "DlssgPascalContract.h"
#include <Windows.h>
#include <bcrypt.h>
#include <map>
#include <string>
#include <stdexcept>
#include <algorithm>
namespace TheosRenderPipeline::DlssgPascal {
struct EntryInfo {unsigned parameterBytes=0,shared=0;std::array<unsigned,3> required{},maximum{};std::vector<std::array<unsigned,2>> parameters;};
static void Require(bool good,const std::string& why){if(!good)throw std::runtime_error(why);}
static void Bounds(const EntryInfo& e,const std::array<unsigned,3>& b,unsigned dynamic){
 Require(b[0]<=1024&&b[1]<=1024&&b[2]<=64,"block dimensions"); auto threads=(unsigned long long)b[0]*b[1]*b[2];Require(threads&&threads<=1024&&b[0]<=1024&&b[1]<=1024&&b[2]<=64,"illegal block");
 if(e.required[0])Require(b==e.required,"compiled reqntid mismatch");
 if(e.maximum[0]) {for(auto d:e.maximum)Require(d&&d<=1024,"compiled maxntid extent");Require(threads<=(unsigned long long)e.maximum[0]*e.maximum[1]*e.maximum[2],"compiled maxntid mismatch");}
 Require((unsigned long long)e.shared+dynamic<=49152,"shared memory bound");
}
template<class T>static T Get(const std::vector<unsigned char>& b,size_t at){Require(at<=b.size()&&sizeof(T)<=b.size()-at,"truncated ELF");T v;memcpy(&v,b.data()+at,sizeof(v));return v;}
static std::map<std::string,EntryInfo> Inspect(const std::vector<unsigned char>& b){
 Require(b.size()>=64&&!memcmp(b.data(),"\x7f" "ELF\x02\x01",6)&&Get<unsigned short>(b,18)==190&&(Get<unsigned>(b,48)&255)==61,"not an SM61 CUDA ELF");
 auto sh=Get<unsigned long long>(b,40);auto count=Get<unsigned short>(b,60),names=Get<unsigned short>(b,62);
 Require(Get<unsigned short>(b,58)==64&&names<count&&sh<=b.size()&&size_t(count)*64<=b.size()-sh,"ELF sections");
 auto namesAt=Get<unsigned long long>(b,sh+names*64+24),namesSize=Get<unsigned long long>(b,sh+names*64+32);
 Require(namesAt<=b.size()&&namesSize<=b.size()-namesAt,"ELF names");std::map<std::string,EntryInfo> out;std::map<std::string,unsigned> shared;
 for(unsigned s=0;s<count;++s){auto row=sh+s*64;auto ni=Get<unsigned>(b,row);Require(ni<namesSize,"section name offset");auto first=(const char*)b.data()+namesAt+ni;auto end=(const char*)memchr(first,0,namesSize-ni);Require(end,"unterminated section");std::string name(first,end);auto off=Get<unsigned long long>(b,row+24),sz=Get<unsigned long long>(b,row+32);
  if(name.starts_with(".nv.shared.")){Require(sz<=49152&&!shared.contains(name.substr(11)),"compiled shared extent");shared[name.substr(11)]=(unsigned)sz;continue;}
  if(!name.starts_with(".nv.info."))continue;
  Require(off<=b.size()&&sz<=b.size()-off,"ELF info bounds");Require(!out.contains(name.substr(9)),"duplicate compiled entry");auto& e=out[name.substr(9)];std::map<unsigned,std::array<unsigned,2>> parameters;
  for(size_t p=off;p<off+sz;){Require(p+4<=off+sz,"ELF attribute header");auto fmt=b[p],attr=b[p+1];auto val=Get<unsigned short>(b,p+2);size_t length=fmt==4?val:0;Require(fmt>=1&&fmt<=4&&p+4+length<=off+sz,"ELF attribute size");
   if(attr==0x19){Require(fmt==3,"parameter size format");e.parameterBytes=val;}
   if(attr==0x17){Require(fmt==4&&length==12,"parameter info format");auto ordinal=Get<unsigned short>(b,p+8),offset=Get<unsigned short>(b,p+10);auto size=Get<unsigned>(b,p+12)>>18;Require(!parameters.contains(ordinal),"duplicate parameter");parameters[ordinal]={offset,size};}
   if(attr==0x05||attr==0x10){Require(fmt==4&&length==12,"compiled launch-bound format");auto& dims=attr==0x05?e.maximum:e.required;for(int d=0;d<3;++d)dims[d]=Get<unsigned>(b,p+4+4*d);}
   p+=4+length;
  }
  for(auto& [ordinal,param]:parameters){Require(ordinal==e.parameters.size(),"parameter ordinal gap");e.parameters.push_back(param);}
 }
 for(auto& [name,e]:out)e.shared=shared[name];Require(!out.empty(),"no compiled entries");return out;
}

#include "DlssgPascalAbi.h"
// DG2: immutable translated HC1 container. All integers are little-endian u32.
struct Candidate {
 std::array<std::vector<unsigned char>,71> blobs;
 std::array<std::map<std::string,EntryInfo>,71> entries;
 struct Rule { unsigned program,width,height; std::array<unsigned,3> originalGrid,originalBlock,grid,block; unsigned originalShared,shared,argumentBytes; bool operator==(const Rule&) const = default; };
 std::vector<Rule> rules;
};
inline std::array<unsigned char,32> Sha256(std::span<const unsigned char> bytes) {
 BCRYPT_ALG_HANDLE alg{}; BCRYPT_HASH_HANDLE hash{}; std::array<unsigned char,32> digest{};
 Require(BCryptOpenAlgorithmProvider(&alg,BCRYPT_SHA256_ALGORITHM,nullptr,0)>=0,"SHA provider");
 auto status=BCryptCreateHash(alg,&hash,nullptr,0,nullptr,0,0);
 if(status>=0) status=BCryptHashData(hash,const_cast<PUCHAR>(bytes.data()),static_cast<ULONG>(bytes.size()),0);
 if(status>=0) status=BCryptFinishHash(hash,digest.data(),32,0);
 if(hash)BCryptDestroyHash(hash);BCryptCloseAlgorithmProvider(alg,0);Require(status>=0,"SHA failure");return digest;
}
inline Candidate ReadCandidate(const std::vector<unsigned char>& bytes) {
 Require(bytes.size()>=48&&bytes.size()<=32*1024*1024&&!memcmp(bytes.data(),"TRPDG2\0\0",8),"candidate header");
 Require(Get<unsigned>(bytes,8)==71,"candidate program count");
 constexpr char hex[]="0123456789ABCDEF";
 for(unsigned i=0;i<32;++i)Require(hex[bytes[16+i]>>4]==kProviderSha[2*i]&&hex[bytes[16+i]&15]==kProviderSha[2*i+1],"candidate provider");
 auto count=Get<unsigned>(bytes,12);Require(count>0&&count<=4096,"candidate rule count");size_t cursor=48;Candidate out;
 for(unsigned id=0;id<71;++id) {
  auto length=Get<unsigned>(bytes,cursor);cursor+=4;Require(length>=64&&length<=bytes.size()-cursor&&32<=bytes.size()-cursor-length,"candidate blob bounds");
  auto digest=Sha256(std::span(bytes).subspan(cursor+32,length));Require(!memcmp(digest.data(),bytes.data()+cursor,32),"candidate program hash");cursor+=32;
  std::vector<unsigned char> blob(bytes.begin()+cursor,bytes.begin()+cursor+length);cursor+=length;
  auto info=Inspect(blob),expected=ExpectedAbi(id);Require(info.size()==expected.size(),"entry count");
  for(auto& [name,e]:info) {auto it=expected.find(name);Require(it!=expected.end()&&e.parameters==it->second.parameters&&e.parameterBytes==it->second.parameterBytes,"compiled entry/ABI");}
  out.entries[id]=std::move(info);out.blobs[id]=std::move(blob);
 }
 Require(cursor<=bytes.size()&&size_t(count)*20*4==bytes.size()-cursor,"candidate rule bytes");
 for(unsigned i=0;i<count;++i) {
  std::array<unsigned,20> v{};memcpy(v.data(),bytes.data()+cursor,80);cursor+=80;
  Candidate::Rule r{v[0],v[1],v[2],{v[3],v[4],v[5]},{v[6],v[7],v[8]},{v[9],v[10],v[11]},{v[12],v[13],v[14]},v[15],v[16],v[17]};
  Require(r.program<out.blobs.size()&&((r.width==1920&&r.height==1080)||(r.width==2560&&r.height==1440))&&!v[18]&&!v[19],"rule identity");
  if (r.program == 70) {
      const std::array<unsigned,3> grid = r.width == 1920 ? std::array{60u,34u,1u} : std::array{80u,45u,1u};
      Require(r.originalGrid == grid && r.grid == grid && r.originalBlock == std::array{324u,1u,1u} &&
              r.block == r.originalBlock && !r.originalShared && !r.shared && r.argumentBytes == 144,
              "unqualified temporal-final descriptor");
  }
  for(auto dims:{r.originalGrid,r.originalBlock,r.grid,r.block})for(auto d:dims)Require(d&&d<=2147483647,"rule dimension");
  for(auto& [name,e]:out.entries[r.program]) {Bounds(e,r.block,r.shared);Require(r.argumentBytes==e.parameterBytes,"rule argument bytes");}
  for(auto& prior:out.rules)Require(!(prior.program==r.program&&prior.width==r.width&&prior.height==r.height&&prior.originalGrid==r.originalGrid&&prior.originalBlock==r.originalBlock&&prior.originalShared==r.originalShared),"duplicate rule");
  out.rules.push_back(r);
 }
 return out;
}
inline const Candidate::Rule* MatchRule(const Candidate& c,unsigned program,unsigned width,unsigned height,const std::array<unsigned,3>& grid,const std::array<unsigned,3>& block,unsigned shared,unsigned argumentBytes) {
 const Candidate::Rule* match=nullptr;
 for(const auto& r:c.rules) if(r.program==program&&r.width==width&&r.height==height&&r.originalGrid==grid&&r.originalBlock==block&&r.originalShared==shared&&r.argumentBytes==argumentBytes) {Require(!match,"ambiguous original geometry");match=&r;}
 return match;
}
inline std::vector<unsigned char> WrapCandidate(const std::vector<unsigned char>& b) {
 std::vector<unsigned char> out(80+b.size());auto put=[&]<class T>(size_t at,T v){memcpy(out.data()+at,&v,sizeof(v));};
 put(0,0xba55ed50u);put(4,0x00100001u);put(8,(unsigned long long)b.size()+64);put(16,0x01010002u);put(20,64u);put(24,(unsigned long long)b.size());put(40,0x00010007u);put(44,61u);put(56,0x41ull);memcpy(out.data()+80,b.data(),b.size());return out;
}
}
