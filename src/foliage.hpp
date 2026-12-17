#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#pragma comment(lib,"bcrypt.lib")

namespace foliage {
using u8=unsigned char;
using u32=uint32_t;
using u64=uint64_t;
constexpr u32 maximum=1024u*1024u;
enum class Stage : u32 { wind=1 };
struct Record {
    u64 key;
    u32 size,offset,bytes;
    Stage stage;
    u8 before[32],after[32];
};
static_assert(sizeof(Record)==88);

inline bool verify(const void *src,size_t size,const u8 (&expected)[32]) noexcept {
    if(!src || size<32 || size>maximum)return false;
    BCRYPT_ALG_HANDLE alg=nullptr;
    BCRYPT_HASH_HANDLE hash=nullptr;
    u8 digest[32]{};
    const bool success=BCryptOpenAlgorithmProvider(&alg,BCRYPT_SHA256_ALGORITHM,nullptr,0)>=0 &&
        BCryptCreateHash(alg,&hash,nullptr,0,nullptr,0,0)>=0 &&
        BCryptHashData(hash,(PUCHAR)src,static_cast<ULONG>(size),0)>=0 &&
        BCryptFinishHash(hash,digest,sizeof(digest),0)>=0;
    if(hash)BCryptDestroyHash(hash);
    if(alg)BCryptCloseAlgorithmProvider(alg,0);
    return success && !std::memcmp(digest,expected,32);
}

template<class T> inline T get(const u8 *p) noexcept {
    T value;
    std::memcpy(&value,p,sizeof value);
    return value;
}
struct Stream {
    const u8 *p,*end;
    bool read(u32 &value) noexcept {
        value=0;
        for(u32 shift=0;shift<=28;shift+=7) {
            if(p==end)return false;
            const u32 c=*p++;
            if(shift==28 && c>15)return false;
            value|=(c&127)<<shift;
            if(c<128)return true;
        }
        return false;
    }
    // A group holds an XOR span followed by an unchanged bit range
    // from the original shader. DXIL instructions need not be byte aligned.
    bool decode(const u8 *src,u32 size,u8 *dst,u32 count) noexcept {
        u32 pos=0;
        while(pos<count) {
            u32 run=0,bits=0;
            if(!read(run) || run>count-pos || size_t(end-p)<run)return false;
            for(u32 k=0;k<run;++k,++pos)dst[pos]=src[pos%size]^*p++;
            if(pos==count)break;
            if(!read(run) || !run || run>count-pos || !read(bits) ||
                bits>size*8 || run>(size*8-bits)/8)return false;
            const u32 from=bits/8,shift=bits&7;
            if(!shift)std::memcpy(dst+pos,src+from,run);
            else for(u32 k=0;k<run;++k)
                dst[pos+k]=static_cast<u8>(get<uint16_t>(src+from+k)>>shift);
            pos+=run;
        }
        return pos==count && p==end;
    }
};

struct Table {
    const u8 *entries=nullptr,*edits=nullptr;
    u32 count=0;
    bool load(const void *data,size_t size) noexcept {
        *this={};
        const auto *p=static_cast<const u8*>(data);
        if(!p || size<16 || std::memcmp(p,"FLD2",4) || get<u32>(p+8)!=sizeof(Record))return false;
        const u32 n=get<u32>(p+4), span=get<u32>(p+12);
        if(!n || n>65536 || size!=16+n*sizeof(Record)+span || span>32*maximum)return false;
        const auto *index=p+16;
        u64 prev=0;
        u32 pos=0;
        for(u32 j=0;j<n;++j) {
            const auto r=get<Record>(index+j*sizeof(Record));
            if(r.key<=prev || r.size<32 || r.size>maximum || r.offset!=pos || !r.bytes ||
               r.bytes>span-pos || r.stage!=Stage::wind)return false;
            pos+=r.bytes;
            prev=r.key;
        }
        if(pos!=span)return false;
        entries=index;edits=index+n*sizeof(Record);count=n;
        return true;
    }
    bool resource(HMODULE lib, WORD id=101) noexcept {
        HRSRC e=FindResourceW(lib,MAKEINTRESOURCEW(id),MAKEINTRESOURCEW(10));
        if(!e)return false;
        auto raw=LoadResource(lib,e);
        return raw && load(LockResource(raw),SizeofResource(lib,e));
    }
    enum class Result { unknown,rejected,ready };
    // The short key is used only for the lookup. We verify both complete
    // containers so a changed game build cannot silently receive a stale edit.
    Result apply(const void *data,size_t size,std::unique_ptr<u8[]> &out,u32 &length) const noexcept {
        out.reset();length=0;
        const auto *src=static_cast<const u8*>(data);
        if(!src || size<32 || size>maximum || std::memcmp(src,"DXBC",4) ||
            get<u32>(src+24)!=size)return Result::unknown;
        const u64 tag=get<u64>(src+4);
        u32 l=0,r=count;
        while(l<r) {
            const u32 m=l+(r-l)/2;
            if(get<u64>(entries+m*sizeof(Record))<tag)l=m+1;else r=m;
        }
        if(l==count)return Result::unknown;
        const auto rec=get<Record>(entries+l*sizeof(Record));
        if(rec.key!=tag)return Result::unknown;
        if(rec.size!=size || !verify(src,size,rec.before))return Result::rejected;
        Stream d{edits+rec.offset,edits+rec.offset+rec.bytes};
        u32 n=0;
        if(!d.read(n) || n<32 || n>maximum)return Result::rejected;
        std::unique_ptr<u8[]> buf(new(std::nothrow)u8[n]);
        if(!buf || !d.decode(src,rec.size,buf.get(),n) ||
           std::memcmp(buf.get(),"DXBC",4) || get<u32>(buf.get()+24)!=n ||
           !verify(buf.get(),n,rec.after))return Result::rejected;
        out=std::move(buf);length=n;
        return Result::ready;
    }
};
}
