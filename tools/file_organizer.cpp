#include "json.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <map>
#include <algorithm>
#include <cctype>

using json = nlohmann::json;
namespace fs = std::filesystem;

static std::string lower_ext(const std::string& p){ std::string e=fs::path(p).extension().string(); for(auto&c:e) c=(char)std::tolower((unsigned char)c); return e; }
static std::string category_of(const std::string& p){
    std::string e=lower_ext(p);
    static std::vector<std::string> img={".jpg",".jpeg",".png",".tif",".tiff",".heic",".webp",".bmp",".gif"};
    static std::vector<std::string> vid={".mp4",".mov",".mkv",".avi",".webm",".m4v"};
    static std::vector<std::string> aud={".mp3",".flac",".wav",".aac",".m4a",".ogg",".opus"};
    static std::vector<std::string> doc={".pdf",".doc",".docx",".txt",".rtf"};
    auto in=[&](const std::vector<std::string>&v){ for(auto&x:v) if(x==e) return true; return false; };
    if(in(img)) return "images";
    if(in(vid)) return "videos";
    if(in(aud)) return "audio";
    if(in(doc)) return "documents";
    return "other";
}

static std::string unique_dest(fs::path dir, const std::string& filename){
    fs::path dest=dir/filename;
    if(!fs::exists(dest)) return dest.string();
    std::string stem=fs::path(filename).stem().string();
    std::string ext=fs::path(filename).extension().string();
    int i=1;
    while(true){
        std::string name=stem+"_"+std::to_string(i)+ext;
        dest=dir/name;
        if(!fs::exists(dest)) return dest.string();
        i++;
    }
}

static bool move_file(const std::string& src,const std::string& dst){
    std::error_code ec;
    fs::rename(src,dst,ec);
    if(!ec) return true;
    // cross-filesystem fallback
    fs::copy_file(src,dst,fs::copy_options::overwrite_existing,ec);
    if(ec) return false;
    // verify size
    if(fs::file_size(src)!=fs::file_size(dst)) return false;
    fs::remove(src,ec);
    return !ec;
}

int main(int argc,char**argv){
    std::string inv="file_inventory.json";
    std::string recs="duplicate_recommendations.json";
    std::string review="File_Review";
    std::string out="file_operations.json";
    bool dryrun=false;
    for(int i=1;i<argc;++i){
        std::string a=argv[i];
        if(a=="--inventory"&&i+1<argc) inv=argv[++i];
        else if(a=="--recommendations"&&i+1<argc) recs=argv[++i];
        else if(a=="--review-root"&&i+1<argc) review=argv[++i];
        else if(a=="--output"&&i+1<argc) out=argv[++i];
        else if(a=="--dry-run") dryrun=true;
        else if(a=="--help"||a=="-h"){ std::cout<<"Usage: file_organizer --inventory ... --recommendations ... --review-root File_Review --output file_operations.json [--dry-run]\n"; return 0; }
    }
    std::ifstream ifs(inv); json ij; if(ifs) ifs>>ij;
    std::ifstream rfs(recs); json rj; if(rfs) rfs>>rj;

    std::map<std::string,std::string> id2path;
    std::map<std::string,long long> id2size;
    if(ij.contains("files")) for(auto&f:ij["files"]){ id2path[f["file_id"]]=f["path"]; id2size[f["file_id"]]=f.value("size_bytes",0); }

    // collect move ids
    std::vector<std::string> tomove;
    if(rj.contains("recommendations")) for(auto&r:rj["recommendations"]){
        if(r.contains("move_file_ids")) for(auto&id:r["move_file_ids"]) tomove.push_back(id.get<std::string>());
    }
    // zero-byte
    std::vector<std::string> zerobyte;
    if(ij.contains("files")) for(auto&f:ij["files"]){
        if(f.value("size_bytes",0)==0) zerobyte.push_back(f["file_id"].get<std::string>());
    }

    json ops=json::array();
    // create review dirs
    if(!dryrun){
        fs::create_directories(review+"/duplicates/images");
        fs::create_directories(review+"/duplicates/videos");
        fs::create_directories(review+"/duplicates/audio");
        fs::create_directories(review+"/duplicates/documents");
        fs::create_directories(review+"/duplicates/other");
        fs::create_directories(review+"/zero_size");
    }

    auto record=[&](const std::string& fid,const std::string& oldp,const std::string& newp,const std::string& status,const std::string& reason){
        json o;
        o["file_id"]=fid;
        o["status"]=status;
        o["old_path"]=oldp;
        o["new_path"]=newp;
        o["reason"]=reason;
        ops.push_back(o);
    };

    for(auto&fid:tomove){
        std::string src=id2path[fid];
        std::string cat=category_of(src);
        std::string subdir=review+"/duplicates/"+cat;
        if(!dryrun) fs::create_directories(subdir);
        std::string dst=unique_dest(subdir, fs::path(src).filename().string());
        if(dryrun){
            record(fid,src,dst,"planned","duplicate");
        } else {
            if(move_file(src,dst)){
                record(fid,src,dst,"moved","duplicate");
            } else {
                record(fid,src,dst,"failed","move error");
            }
        }
    }
    for(auto&fid:zerobyte){
        std::string src=id2path[fid];
        std::string subdir=review+"/zero_size";
        if(!dryrun) fs::create_directories(subdir);
        std::string dst=unique_dest(subdir, fs::path(src).filename().string());
        if(dryrun){
            record(fid,src,dst,"planned","zero_byte");
        } else {
            if(move_file(src,dst)) record(fid,src,dst,"moved","zero_byte");
            else record(fid,src,dst,"failed","move error");
        }
    }

    json manifest;
    manifest["schema_version"]="1.0";
    manifest["tool"]="file_organizer";
    manifest["dry_run"]=dryrun;
    manifest["operations"]=ops;
    std::ofstream ofs(out);
    ofs<<manifest.dump(2);
    std::cout<<"Operations: "<<ops.size()<<" (dry_run="<<dryrun<<") -> "<<out<<"\n";
    return 0;
}
