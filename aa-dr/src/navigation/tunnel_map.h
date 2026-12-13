#ifndef MX5_NAVIGATION_TUNNEL_MAP_H
#define MX5_NAVIGATION_TUNNEL_MAP_H
// On-device OSM tunnel centrelines for the BETA tunnel replacement
// (validation/TUNNEL_MAP_STEER_2026-11-14.md).
//
// A compact derived database of OSM tunnel centrelines (tools/osm_tunnels.py,
// ODbL 1.0; shipped as tunnels-v1.bin). When the GPS is lost and the last
// accepted fix matches exactly one chain, the pipeline steers the BETA core's
// heading along the chain tangent (Pipeline::beta_step); the core still
// integrates its own position, so nothing here produces a position. Nothing
// runs without a unique match: callers keep the ordinary BETA DR. No I/O,
// allocation or lock in match/tangent/point; load() runs once at worker start.
//
// The entry gates are those of the counterfactual evaluator
// (tools/map_aid_eval.py GATE_*): lateral <= TUNNEL_MAP_LATERAL_M,
// along-position in [TUNNEL_MAP_S_MIN_M, min(TUNNEL_MAP_S_MAX_M,
// length - TUNNEL_MAP_END_MARGIN_M)], |entry course - chain tangent| <=
// TUNNEL_MAP_HEADING_DEG, one candidate only, fix no older than
// TUNNEL_MAP_MAX_AGE_S and at least TUNNEL_MAP_MIN_KMH. Chains shorter than
// TUNNEL_MAP_MIN_LENGTH_M are not candidates at all.
#include <cmath>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace mx5 { namespace navigation {

// Binary format written by tools/osm_tunnels.py bin_image(): little-endian.
// Version 2 stores latitude/longitude as int32 1e-7 degrees (the evaluator's
// precision; the f32 points of MX5TUN01 v1 quantized to 0.4-0.7 m and made
// short-chord tangents noisy). A v1 file is rejected, never reinterpreted.
static const char TUNNEL_MAP_MAGIC[8]={'M','X','5','T','U','N','0','2'};
static const uint32_t TUNNEL_MAP_VERSION=2;
static const double TUNNEL_MAP_PI=3.14159265358979323846;
static const double TUNNEL_MAP_DEG=180.0/TUNNEL_MAP_PI;

struct TunnelMapPoint {
    int32_t lat_e7, lon_e7;   // 1e-7 degrees
    double lat() const { return lat_e7*1e-7; }
    double lon() const { return lon_e7*1e-7; }
};
struct TunnelMapChain {
    uint32_t first;      // index of the first point
    uint16_t count;      // number of points, >= 2
    uint16_t flags;      // bit0 one-way, bit1 fork/loop end (written, not used)
    float length_m;
    int32_t lat_min_e7, lat_max_e7, lon_min_e7, lon_max_e7;   // bounds, 1e-7 degrees
    uint32_t reserved;
};
struct TunnelMap {
    TunnelMapChain* chains;
    TunnelMapPoint* points;
    uint32_t nchains, npoints;
    void* allocation;    // one block owned by the map
    float shortest_m;    // the shortest stored chain (record only: the boot row)
};
struct TunnelMatch {
    uint32_t chain_index;
    double s_m;          // along-position of the entry projection (m)
    double lateral_m;    // distance from the centreline at entry (m)
    double dh_deg;       // entry course minus chain tangent (deg, [-180,180))
};
// Why the entry check ended as it did (record only: the tunnel_map row).
// NO_FIX and FRAME are set by the caller (Pipeline::tunnel_lock).
enum TunnelMapWhy {
    TUNNEL_WHY_UNCHECKED=0,   // no check ran (no map loaded, or not the steering profile)
    TUNNEL_WHY_MATCH=1,       // exactly one chain passed every gate
    TUNNEL_WHY_NO_FIX=2,      // no accepted fix to match
    TUNNEL_WHY_INPUT=3,       // the fix or its course is not a number
    TUNNEL_WHY_SPEED=4,       // slower than TUNNEL_MAP_MIN_KMH
    TUNNEL_WHY_AGE=5,         // fix older than TUNNEL_MAP_MAX_AGE_S (or no fix time)
    TUNNEL_WHY_NO_CHAIN=6,    // no chain of at least TUNNEL_MAP_MIN_LENGTH_M near the fix
    TUNNEL_WHY_SIDE=7,        // nearest chain: more than TUNNEL_MAP_LATERAL_M beside it
    TUNNEL_WHY_PORTAL=8,      // nearest chain: outside the along-position window
    TUNNEL_WHY_HEADING=9,     // nearest chain: course more than TUNNEL_MAP_HEADING_DEG off
    TUNNEL_WHY_AMBIGUOUS=10,  // two chains passed the gates
    TUNNEL_WHY_FRAME=11,      // matched, but the core distance or metric frame is unusable
    TUNNEL_WHYS=12
};
// What the entry check saw (record only). The values are those of the matched
// chain, else of the nearest candidate (smallest side distance) among the
// chains the loop projected; near is false when there was none.
struct TunnelMatchInfo {
    unsigned why;        // TunnelMapWhy
    unsigned candidates; // chains of the minimum length whose padded bounds hold the fix
    bool near;
    double lateral_m, s_m, dh_deg, length_m;
};

// Entry gates: the evaluator's values (tools/map_aid_eval.py GATE_LATERAL_M,
// GATE_S_MIN_M, GATE_S_MAX_M, GATE_END_MARGIN_M, GATE_HEADING_DEG,
// GATE_MIN_KMH, GATE_MAX_AGE_S).
static const double TUNNEL_MAP_LATERAL_M=15.0;
static const double TUNNEL_MAP_S_MIN_M=-60.0;
static const double TUNNEL_MAP_S_MAX_M=150.0;
static const double TUNNEL_MAP_END_MARGIN_M=100.0;
static const double TUNNEL_MAP_HEADING_DEG=20.0;
static const double TUNNEL_MAP_MIN_KMH=5.0;
static const double TUNNEL_MAP_MAX_AGE_S=2.0;
// Shorter chains are never candidates (nor counted for the uniqueness check);
// tools/osm_tunnels.py --min-length-m leaves them out of the shipped file.
// 300 m since 2026-12-10 (validation/TUNNEL_MAP_SHORT_2026-12-10.md): 300-500 m
// tunnels lock on every recorded drive without a harmful match; below 300 m the
// replayed drives have matches beside the tunnel that end up to 336 m off.
static const double TUNNEL_MAP_MIN_LENGTH_M=300.0;
// Loader limit on the points of one chain (the real database: at most 55).
static const uint16_t TUNNEL_MAP_MAX_POINTS=4096;
static const uint16_t TUNNEL_MAP_FLAG_ONEWAY=1u;
// Yaw-mismatch release (tools/map_aid_eval.py RELEASE_WINDOW_S,
// RELEASE_CHECK_S and the TANG limit): once per second, the sensor heading
// change over the last 10 s is compared with the tangent change over the same
// wheel distance; more than 20 deg apart ends the steering.
static const double TUNNEL_MAP_RELEASE_WINDOW_S=10.0;
static const double TUNNEL_MAP_RELEASE_CHECK_S=1.0;
static const double TUNNEL_MAP_RELEASE_DEG=20.0;
// The evaluator's local metric frame.
static const double TUNNEL_MAP_EARTH_M_PER_DEG_LAT=111132.954;
static const double TUNNEL_MAP_EARTH_M_PER_DEG_LON=111412.84;

inline double tunnel_map_ang_deg(double a) {
    double r=fmod(a+180.0,360.0);
    if (r<0.0) r+=360.0;
    return r-180.0;
}
inline double tunnel_map_bearing_deg(double east,double north) {
    double b=atan2(east,north)*TUNNEL_MAP_DEG;
    if (b<0.0) b+=360.0;
    return b;
}
inline double tunnel_map_m_per_deg_lat(double lat_deg) {
    return TUNNEL_MAP_EARTH_M_PER_DEG_LAT-559.822*cos(2.0*lat_deg/TUNNEL_MAP_DEG);
}
inline double tunnel_map_m_per_deg_lon(double lat_deg) {
    return TUNNEL_MAP_EARTH_M_PER_DEG_LON*cos(lat_deg/TUNNEL_MAP_DEG);
}

// Closest point of the fix (at the local origin) to one chain. Distances in
// metres; a 60 m extension before the first point matches the evaluator.
inline bool tunnel_map_project(const TunnelMap* m,const TunnelMapChain& c,
                               double lat,double lon,double mLat,double mLon,
                               double* out_s,double* out_dist,double* out_tangent_deg) {
    if (!m||!m->points||c.count<2) return false;
    const uint32_t n=c.count;
    bool have=false;
    double best=0.0,best_s=0.0,best_tan=0.0,cum=0.0;
    for (uint32_t i=0;i+1<n;++i) {
        const TunnelMapPoint& a=m->points[c.first+i];
        const TunnelMapPoint& b=m->points[c.first+i+1];
        const double ax=(a.lon()-lon)*mLon, ay=(a.lat()-lat)*mLat;
        const double bx=(b.lon()-lon)*mLon, by=(b.lat()-lat)*mLat;
        const double dx=bx-ax, dy=by-ay;
        const double seg=sqrt(dx*dx+dy*dy);
        if (seg<1e-9) { cum+=0.0; continue; }
        const double lo=(i==0)?TUNNEL_MAP_S_MIN_M:0.0;
        double t=-(ax*dx+ay*dy)/(seg*seg);
        if (t<lo/seg) t=lo/seg;
        if (t>1.0) t=1.0;
        const double qx=ax+dx*t, qy=ay+dy*t;
        const double dist=sqrt(qx*qx+qy*qy);
        if (!have||dist<best) {
            have=true; best=dist; best_s=cum+t*seg; best_tan=atan2(dx,dy)*TUNNEL_MAP_DEG;
        }
        cum+=seg;
    }
    if (!have) return false;
    if (out_s) *out_s=best_s;
    if (out_dist) *out_dist=best;
    if (out_tangent_deg) *out_tangent_deg=best_tan;
    return true;
}

// The gate that rejects a projected candidate, in the order the match loop
// applies them (TUNNEL_WHY_MATCH: none).
inline unsigned tunnel_map_gate(double dist,double s,double dh,double length_m) {
    const double sMax=length_m-TUNNEL_MAP_END_MARGIN_M;
    const double sHi=TUNNEL_MAP_S_MAX_M<sMax?TUNNEL_MAP_S_MAX_M:sMax;
    if (!(dist<=TUNNEL_MAP_LATERAL_M)) return TUNNEL_WHY_SIDE;
    if (!(s>=TUNNEL_MAP_S_MIN_M&&s<=sHi)) return TUNNEL_WHY_PORTAL;
    if (fabs(dh)>TUNNEL_MAP_HEADING_DEG) return TUNNEL_WHY_HEADING;
    return TUNNEL_WHY_MATCH;
}
// A unique entry match, or false (no/ambiguous match; callers keep the DR).
// info (optional, record only) receives what this one search saw; it changes
// no result.
inline bool tunnel_map_match(const TunnelMap* m,double lat,double lon,double course_deg,
                             double speed_kmh,double age_s,TunnelMatch* out,TunnelMatchInfo* info=0) {
    if (info) { *info=TunnelMatchInfo(); info->why=TUNNEL_WHY_INPUT; }
    if (!m||!m->chains||!m->points||m->nchains==0) return false;
    if (!std::isfinite(lat)||!std::isfinite(lon)||!std::isfinite(course_deg)) return false;
    if (!(speed_kmh>=TUNNEL_MAP_MIN_KMH)||!std::isfinite(age_s)||age_s<0.0||age_s>TUNNEL_MAP_MAX_AGE_S) {
        if (info) info->why=!(speed_kmh>=TUNNEL_MAP_MIN_KMH)?TUNNEL_WHY_SPEED:TUNNEL_WHY_AGE;
        return false;
    }
    const double mLat=tunnel_map_m_per_deg_lat(lat), mLon=tunnel_map_m_per_deg_lon(lat);
    if (!(mLon>1.0)) return false;
    // The gates pad the bounding box by the lateral gate and by the 60 m
    // before-the-first-point extension (a fix lost just before the portal is
    // still a valid entry even though it lies outside the chain's own bbox).
    const double padM=TUNNEL_MAP_LATERAL_M-TUNNEL_MAP_S_MIN_M;
    const double latPad=padM/mLat, lonPad=padM/mLon;
    bool found=false;
    TunnelMatch best=TunnelMatch();
    for (uint32_t i=0;i<m->nchains;++i) {
        const TunnelMapChain& c=m->chains[i];
        if (c.count<2||!(c.length_m>=TUNNEL_MAP_MIN_LENGTH_M)) continue;
        if (lat<c.lat_min_e7*1e-7-latPad||lat>c.lat_max_e7*1e-7+latPad||
            lon<c.lon_min_e7*1e-7-lonPad||lon>c.lon_max_e7*1e-7+lonPad) continue;
        double s,dist,tan;
        if (!tunnel_map_project(m,c,lat,lon,mLat,mLon,&s,&dist,&tan)) continue;
        const double dh=tunnel_map_ang_deg(course_deg-tan);
        if (info) {
            ++info->candidates;
            if (!info->near||dist<info->lateral_m) {
                info->near=true; info->lateral_m=dist; info->s_m=s; info->dh_deg=dh; info->length_m=c.length_m;
            }
        }
        if (tunnel_map_gate(dist,s,dh,c.length_m)!=TUNNEL_WHY_MATCH) continue;
        if (found) {   // ambiguous: two chains pass the gates
            if (info) info->why=TUNNEL_WHY_AMBIGUOUS;
            return false;
        }
        found=true;
        best.chain_index=i; best.s_m=s; best.lateral_m=dist; best.dh_deg=dh;
    }
    if (info) {
        if (found) {
            info->why=TUNNEL_WHY_MATCH; info->lateral_m=best.lateral_m; info->s_m=best.s_m; info->dh_deg=best.dh_deg;
            info->length_m=m->chains[best.chain_index].length_m;
        } else {
            info->why=info->near?tunnel_map_gate(info->lateral_m,info->s_m,info->dh_deg,info->length_m)
                                :unsigned(TUNNEL_WHY_NO_CHAIN);
        }
    }
    if (!found) return false;
    if (out) *out=best;
    return true;
}

// Chain tangent (deg) at along-distance s; straight extrapolation outside the
// chain. mLat/mLon come from the entry origin (metric frame of the match).
inline double tunnel_map_tangent_deg(const TunnelMap* m,uint32_t chain_index,double s,
                                     double mLat,double mLon) {
    if (!m||!m->chains||!m->points||chain_index>=m->nchains) return 0.0;
    const TunnelMapChain& c=m->chains[chain_index];
    if (c.count<2) return 0.0;
    const uint32_t n=c.count;
    double cum=0.0,tan=0.0;
    for (uint32_t i=0;i+1<n;++i) {
        const TunnelMapPoint& a=m->points[c.first+i];
        const TunnelMapPoint& b=m->points[c.first+i+1];
        const double dx=(double(b.lon_e7)-a.lon_e7)*1e-7*mLon, dy=(double(b.lat_e7)-a.lat_e7)*1e-7*mLat;
        const double seg=sqrt(dx*dx+dy*dy);
        if (seg<1e-9) continue;
        tan=atan2(dx,dy)*TUNNEL_MAP_DEG;
        if (s<=cum+seg||i+2==n) return tan;
        cum+=seg;
    }
    return tan;
}

// Chain point at along-distance s; straight extrapolation outside the chain.
inline bool tunnel_map_point(const TunnelMap* m,uint32_t chain_index,double s,
                             double mLat,double mLon,double* out_lat,double* out_lon) {
    if (!m||!m->chains||!m->points||chain_index>=m->nchains) return false;
    const TunnelMapChain& c=m->chains[chain_index];
    if (c.count<2) return false;
    const uint32_t n=c.count;
    double cum=0.0;
    for (uint32_t i=0;i+1<n;++i) {
        const TunnelMapPoint& a=m->points[c.first+i];
        const TunnelMapPoint& b=m->points[c.first+i+1];
        const double dx=(double(b.lon_e7)-a.lon_e7)*1e-7*mLon, dy=(double(b.lat_e7)-a.lat_e7)*1e-7*mLat;
        const double seg=sqrt(dx*dx+dy*dy);
        if (seg<1e-9) continue;
        if (s<=cum+seg||i+2==n) {
            const double t=(s-cum)/seg;
            if (out_lat) *out_lat=a.lat()+t*(double(b.lat_e7)-a.lat_e7)*1e-7;
            if (out_lon) *out_lon=a.lon()+t*(double(b.lon_e7)-a.lon_e7)*1e-7;
            return true;
        }
        cum+=seg;
    }
    return false;
}

inline void tunnel_map_free(TunnelMap* m) {
    if (!m) return;
    free(m->allocation);
    free(m);
}

// Load the on-device database. Returns 0 on any error (callers keep the DR).
// why (optional, record only): no file to open, or a file that is not a
// usable database.
enum TunnelMapLoad { TUNNEL_MAP_LOADED=0, TUNNEL_MAP_MISSING=1, TUNNEL_MAP_INVALID=2 };
inline TunnelMap* tunnel_map_load(const char* path,int* why=0) {
    if (why) *why=TUNNEL_MAP_MISSING;
    if (!path) return 0;
    FILE* f=fopen(path,"rb");
    if (!f) return 0;
    if (why) *why=TUNNEL_MAP_INVALID;
    unsigned char head[24];
    if (fread(head,1,sizeof head,f)!=sizeof head) { fclose(f); return 0; }
    if (memcmp(head,TUNNEL_MAP_MAGIC,8)!=0) { fclose(f); return 0; }
    uint32_t v,nc,np,pad;
    memcpy(&v,head+8,4); memcpy(&nc,head+12,4); memcpy(&np,head+16,4); memcpy(&pad,head+20,4);
    if (v!=TUNNEL_MAP_VERSION||nc==0||np==0||pad!=0) { fclose(f); return 0; }
    // A corrupt count must fail before any large allocation; the real database
    // has 19290 chains / 47401 points, so these caps are far above any release.
    if (nc>0x400000u||np>0x1000000u) { fclose(f); return 0; }
    const size_t chainBytes=(size_t)nc*sizeof(TunnelMapChain);
    const size_t pointBytes=(size_t)np*sizeof(TunnelMapPoint);
    if (chainBytes>((size_t)-1)-24u-pointBytes) { fclose(f); return 0; }
    const size_t want=24u+chainBytes+pointBytes;
    if (fseek(f,0,SEEK_END)!=0) { fclose(f); return 0; }
    const long end=ftell(f);
    if (end<0||(unsigned long)end!=(unsigned long)want) { fclose(f); return 0; }
    if (fseek(f,24,SEEK_SET)!=0) { fclose(f); return 0; }
    TunnelMap* m=(TunnelMap*)calloc(1,sizeof(TunnelMap));
    if (!m) { fclose(f); return 0; }
    m->allocation=malloc(chainBytes+pointBytes);
    if (!m->allocation) { fclose(f); free(m); return 0; }
    m->chains=(TunnelMapChain*)m->allocation;
    m->points=(TunnelMapPoint*)((unsigned char*)m->allocation+chainBytes);
    m->nchains=nc; m->npoints=np;
    if (fread(m->chains,1,chainBytes,f)!=chainBytes||
        fread(m->points,1,pointBytes,f)!=pointBytes) {
        fclose(f); tunnel_map_free(m); return 0;
    }
    fclose(f);
    for (uint32_t i=0;i<nc;++i) {
        const TunnelMapChain& c=m->chains[i];
        if (c.count<2||c.count>np||c.first>np-c.count) { tunnel_map_free(m); return 0; }
    }
    for (uint32_t i=0;i<np;++i) {
        const TunnelMapPoint& q=m->points[i];
        if (q.lat_e7< -850000000||q.lat_e7>850000000||q.lon_e7< -1800000000||q.lon_e7>1800000000) {
            tunnel_map_free(m); return 0;
        }
    }
    // The stored length drives the s gates and the chain end: it must be the
    // chain's own (within 5 % + 5 m of its summed segments; the builder sums
    // the unsimplified way). A chain is short (the real database's longest
    // has 55 points), which also bounds the per-interval tangent search.
    for (uint32_t i=0;i<nc;++i) {
        const TunnelMapChain& c=m->chains[i];
        if (c.count>TUNNEL_MAP_MAX_POINTS||!std::isfinite(c.length_m)||!(c.length_m>0.0f)) {
            tunnel_map_free(m); return 0;
        }
        if (i==0||c.length_m<m->shortest_m) m->shortest_m=c.length_m;
        const TunnelMapPoint& p0=m->points[c.first];
        const double mLat=tunnel_map_m_per_deg_lat(p0.lat()),mLon=tunnel_map_m_per_deg_lon(p0.lat());
        double sum=0.0;
        for (uint32_t k=0;k+1<c.count;++k) {
            const TunnelMapPoint& a=m->points[c.first+k];
            const TunnelMapPoint& b=m->points[c.first+k+1];
            const double dx=(double(b.lon_e7)-a.lon_e7)*1e-7*mLon, dy=(double(b.lat_e7)-a.lat_e7)*1e-7*mLat;
            sum+=sqrt(dx*dx+dy*dy);
        }
        if (!(fabs(double(c.length_m)-sum)<=0.05*sum+5.0)) { tunnel_map_free(m); return 0; }
    }
    if (why) *why=TUNNEL_MAP_LOADED;
    return m;
}

} }
#endif
