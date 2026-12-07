#include "json.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <map>
#include <algorithm>
#include <cmath>

using json = nlohmann::json;
namespace fs = std::filesystem;

static std::string lower_ext(const std::string& p){ std::string e=fs::path(p).extension().string(); for(auto&c:e) c=(char)std::tolower((unsigned char)c); return e; }

int main(int argc,char**argv){
    std::string groups="duplicate_groups.json";
    std::string inv="file_inventory.json";
    std::string meta="file_metadata.json";
    std::string cfg="config/scoring_rules.json";
    std::string out="duplicate_recommendations.json";
    for(int i=1;i<argc;++i){
        std::string a=argv[i];
        if(a=="--groups"&&i+1<argc) groups=argv[++i];
        else if(a=="--inventory"&&i+1<argc) inv=argv[++i];
        else if(a=="--metadata"&&i+1<argc) meta=argv[++i];
        else if(a=="--config"&&i+1<argc) cfg=argv[++i];
        else if(a=="--output"&&i+1<argc) out=argv[++i];
        else if(a=="--help"||a=="-h"){ std::cout<<"Usage: duplicate_evaluator --groups ... --inventory ... --metadata ... --config ... --output ...\n"; return 0; }
    }
    std::ifstream gfs(groups); json gj; if(gfs) gfs>>gj;
    std::ifstream ifs(inv); json ij; if(ifs) ifs>>ij;
    std::ifstream mfs(meta); json mj; if(mfs) mfs>>mj;
    std::ifstream cfs(cfg); json cj; if(cfs) cfs>>cj;

    std::map<std::string,std::string> id2path;
    std::map<std::string,long long> id2size;
    if(ij.contains("files")) for(auto&f:ij["files"]){ id2path[f["file_id"]]=f["path"]; id2size[f["file_id"]]=f.value("size_bytes",0); }

    auto getmeta=[&](const std::string&id)->json{
        if(!mj.is_object()||!mj.contains("files")) return nullptr;
        for(auto&f:mj["files"]) if(f["file_id"]==id) return f;
        return nullptr;
    };

    // weights
    double w_mc=0.30,w_od=0.20,w_res=0.20,w_fmt=0.10,w_ir=0.10,w_fs=0.05,w_fn=0.05;
    int gap=10;
    if(cj.is_object()&&cj.contains("weights")){
        auto&w=cj["weights"];
        if(w.contains("metadata_completeness")) w_mc=w["metadata_completeness"];
        if(w.contains("original_date")) w_od=w["original_date"];
        if(w.contains("resolution")) w_res=w["resolution"];
        if(w.contains("format_quality")) w_fmt=w["format_quality"];
        if(w.contains("information_richness")) w_ir=w["information_richness"];
        if(w.contains("filesystem_timestamp")) w_fs=w["filesystem_timestamp"];
        if(w.contains("filename_quality")) w_fn=w["filename_quality"];
    }
    if(cj.is_object()&&cj.contains("review_score_gap")) gap=cj["review_score_gap"];

    auto format_score=[&](const std::string& path)->double{
        std::string e=lower_ext(path);
        if(e==".raw"||e==".dng"||e==".cr2"||e==".nef") return 100;
        if(e==".png"||e==".tif"||e==".tiff") return 90;
        if(e==".jpg"||e==".jpeg") return 70;
        if(e==".mp4"||e==".mov"||e==".mkv") return 80;
        if(e==".flac"||e==".wav") return 90;
        if(e==".mp3") return 70;
        if(e==".pdf") return 80;
        return 50;
    };

    json recs=json::array();
    if(gj.contains("duplicate_groups")){
        for(auto&g:gj["duplicate_groups"]){
            std::string gid=g["group_id"];
            std::string dtype=g.value("detection_type","exact");
            std::vector<std::string> ids;
            for(auto&id:g["files"]) ids.push_back(id.get<std::string>());

            // compute per-file raw factor scores
            std::map<std::string,double> mc,od,res,fmt,ir,fsr,fn;
            // resolution max
            long long maxpx=1;
            long long maxsize=1;
            for(auto&id:ids){
                json m=getmeta(id);
                long long px=1;
                if(m.is_object()&&m.contains("metadata")){
                    auto&mm=m["metadata"];
                    if(mm.contains("width")&&mm.contains("height")){
                        try{ px=(long long)mm["width"].get<double>()*(long long)mm["height"].get<double>(); }catch(...){}
                    }
                }
                if(px>maxpx) maxpx=px;
                if(id2size[id]>maxsize) maxsize=id2size[id];
            }
            for(auto&id:ids){
                json m=getmeta(id);
                // metadata completeness: count non-null fields in metadata
                int cnt=0,total=0;
                if(m.is_object()&&m.contains("metadata")&&m["metadata"].is_object()){
                    for(auto it=m["metadata"].begin(); it!=m["metadata"].end(); ++it){ total++; if(!it.value().is_null()) cnt++; }
                }
                mc[id]= (total>0)? (100.0*cnt/total) : 0.0;
                // original date
                bool hasdate=false;
                if(m.is_object()&&m.contains("metadata")&&m["metadata"].is_object()&&m["metadata"].contains("date_time_original")&&!m["metadata"]["date_time_original"].is_null()) hasdate=true;
                od[id]= hasdate?100.0:0.0;
                // resolution
                long long px=1;
                if(m.is_object()&&m.contains("metadata")&&m["metadata"].is_object()&&m["metadata"].contains("width")&&m["metadata"].contains("height")){
                    try{ px=(long long)m["metadata"]["width"].get<double>()*(long long)m["metadata"]["height"].get<double>(); }catch(...){}
                }
                res[id]= 100.0*px/maxpx;
                // format
                fmt[id]=format_score(id2path[id]);
                // info richness / size
                ir[id]= 100.0*id2size[id]/maxsize;
                // filesystem timestamp reliability: default 50
                fsr[id]=50.0;
                // filename quality: prefer longer descriptive names? simple: 60 base + 40 if not generic IMG_ 
                std::string fnm=fs::path(id2path[id]).filename().string();
                double fq=60.0;
                if(fnm.find("IMG_")==std::string::npos && fnm.find("DSC")==std::string::npos) fq=85.0;
                if(fnm.size()>20) fq=std::min(100.0,fq+10);
                fn[id]=fq;
            }

            // total score
            std::map<std::string,double> score;
            for(auto&id:ids){
                score[id]= w_mc*mc[id]+w_od*od[id]+w_res*res[id]+w_fmt*fmt[id]+w_ir*ir[id]+w_fs*fsr[id]+w_fn*fn[id];
            }
            // find keeper
            std::string keeper=ids[0];
            for(auto&id:ids) if(score[id]>score[keeper]) keeper=id;

            // gap
            double maxscore=score[keeper];
            double second=-1;
            for(auto&id:ids) if(id!=keeper && score[id]>second) second=score[id];
            bool close = (second>=0 && (maxscore-second)<=gap);

            // move candidates
            std::vector<std::string> moveids;
            for(auto&id:ids) if(id!=keeper) moveids.push_back(id);

            // classification
            std::string decision;
            if(dtype.rfind("similar_",0)==0){
                decision = "POSSIBLE_DUPLICATE";
            } else if(dtype=="exact"){
                decision = "DUPLICATE";
            } else {
                if(close) decision="REVIEW";
                else decision="DUPLICATE";
            }

            // if review, no move? Plan: REVIEW no automatic move. We'll empty moveids for REVIEW/POSSIBLE
            if(decision=="REVIEW"||decision=="POSSIBLE_DUPLICATE") moveids.clear();

            json r;
            r["group_id"]=gid;
            r["keep_file_id"]=keeper;
            r["move_file_ids"]=moveids;
            r["decision"]=decision;
            r["scores"]=json::object();
            for(auto&id:ids) r["scores"][id]=(int)std::round(score[id]);
            r["reason"]=json::array();
            // reasons for keeper
            if(od[keeper]==100) r["reason"].push_back("Original capture date available");
            if(res[keeper]>=99) r["reason"].push_back("Highest image resolution");
            if(mc[keeper]>=80) r["reason"].push_back("Metadata completeness");
            if(fmt[keeper]>=90) r["reason"].push_back("High format quality");
            if(r["reason"].empty()) r["reason"].push_back("Highest weighted score");
            recs.push_back(r);
        }
    }

    json manifest;
    manifest["schema_version"]="1.0";
    manifest["tool"]="duplicate_evaluator";
    manifest["recommendations"]=recs;
    std::ofstream ofs(out);
    ofs<<manifest.dump(2);
    std::cout<<"Evaluated "<<recs.size()<<" groups -> "<<out<<"\n";
    return 0;
}
