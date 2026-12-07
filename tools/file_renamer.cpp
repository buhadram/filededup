#include "json.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <map>
#include <cctype>
#include <algorithm>

using json = nlohmann::json;
namespace fs = std::filesystem;

static std::string lower_ext(const std::string& p){ std::string e=fs::path(p).extension().string(); for(auto&c:e) c=(char)std::tolower((unsigned char)c); return e; }

static bool parse_embedded_date(const json& m, std::string& out){
    // returns ISO-ish YYYY-MM-DD_hh-mm-ss? We'll return normalized "YYYY-MM-DD_HH-MM-SS"
    if(!m.is_object()||!m.contains("metadata")||!m["metadata"].is_object()) return false;
    auto&mm=m["metadata"];
    std::vector<std::string> keys={"date_time_original","create_date","media_create_date","creation_date","creation_time","recorded_date"};
    std::string raw;
    for(auto&k:keys){
        if(mm.contains(k) && mm[k].is_string()){ raw=mm[k].get<std::string>(); break; }
    }
    // also exif raw keys
    if(raw.empty() && m.contains("exif") && m["exif"].is_object()){
        auto&e=m["exif"];
        for(auto&k:{"DateTimeOriginal","CreateDate","MediaCreateDate","CreationDate"}){
            if(e.contains(k) && e[k].is_string()){ raw=e[k].get<std::string>(); break; }
        }
    }
    if(raw.empty()) return false;
    // normalize separators
    for(auto&c:raw){ if(c==':'||c=='T'||c==' ') c=' '; }
    // expect YYYY MM DD HH MM SS
    std::istringstream iss(raw);
    int Y,Mo,D,h,mi,s;
    char sep;
    if(!(iss>>Y)) return false;
    // handle if first token contains date only?
    // try reading remaining
    // raw like "2024 05 17 14 32 45"
    // If raw was "2024:05:17 14:32:45", after replace -> "2024 05 17 14 32 45"
    if(!(iss>>Mo>>D>>h>>mi>>s)) return false;
    if(Y<1900||Mo<1||Mo>12||D<1||D>31) return false;
    char buf[64];
    std::snprintf(buf,sizeof(buf),"%04d-%02d-%02d_%02d-%02d-%02d",Y,Mo,D,h,mi,s);
    out=buf;
    return true;
}

static std::string unique_dest(const std::string& dir, const std::string& desired){
    fs::path d=dir;
    fs::path target=d/desired;
    if(!fs::exists(target)) return target.string();
    std::string stem=fs::path(desired).stem().string();
    std::string ext=fs::path(desired).extension().string();
    int i=1;
    while(true){
        std::string name=stem+"_"+std::to_string(i)+ext;
        target=d/name;
        if(!fs::exists(target)) return target.string();
        i++;
    }
}

int main(int argc,char**argv){
    std::string inv="file_inventory.json";
    std::string meta="file_metadata.json";
    std::string out="rename_operations.json";
    bool lowercase=false;
    for(int i=1;i<argc;++i){
        std::string a=argv[i];
        if(a=="--input"&&i+1<argc) inv=argv[++i];
        else if(a=="--metadata"&&i+1<argc) meta=argv[++i];
        else if(a=="--output"&&i+1<argc) out=argv[++i];
        else if(a=="--lowercase") lowercase=true;
        else if(a=="--help"||a=="-h"){ std::cout<<"Usage: file_renamer --input file_inventory.json --metadata file_metadata.json [--output rename_operations.json] [--lowercase]\n"; return 0; }
    }
    std::ifstream ifs(inv); json ij; if(ifs) ifs>>ij;
    std::ifstream mfs(meta); json mj; if(mfs) mfs>>mj;

    std::map<std::string,json> id2meta;
    if(mj.is_object()&&mj.contains("files")) for(auto&f:mj["files"]) id2meta[f["file_id"].get<std::string>()]=f;

    json ops=json::array();
    if(ij.contains("files")){
        for(auto&f:ij["files"]){
            std::string fid=f["file_id"].get<std::string>();
            std::string path=f["path"].get<std::string>();
            json m = id2meta.count(fid)? id2meta[fid] : nullptr;
            std::string dateprefix;
            if(!parse_embedded_date(m,dateprefix)){
                json o; o["file_id"]=fid; o["status"]="skipped"; o["reason"]="No valid embedded creation date"; ops.push_back(o);
                continue;
            }
            std::string origname=fs::path(path).filename().string();
            std::string newname=dateprefix+"_"+origname;
            if(lowercase){
                std::string low;
                for(char c:newname) low.push_back((char)std::tolower((unsigned char)c));
                newname=low;
            }
            std::string dir=fs::path(path).parent_path().string();
            std::string dst=unique_dest(dir,newname);
            // rename
            std::error_code ec;
            fs::rename(path,dst,ec);
            std::string status = ec? "failed" : "renamed";
            json o;
            o["file_id"]=fid;
            o["status"]=status;
            o["old_path"]=path;
            o["new_path"]=dst;
            o["metadata_source"]="embedded";
            if(ec) o["reason"]=ec.message();
            ops.push_back(o);
        }
    }

    json manifest;
    manifest["schema_version"]="1.0";
    manifest["tool"]="file_renamer";
    manifest["lowercase"]=lowercase;
    manifest["operations"]=ops;
    std::ofstream ofs(out);
    ofs<<manifest.dump(2);
    std::cout<<"Rename operations: "<<ops.size()<<" (lowercase="<<lowercase<<") -> "<<out<<"\n";
    return 0;
}
