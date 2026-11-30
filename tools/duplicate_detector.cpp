#include "json.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <algorithm>

using json = nlohmann::json;
namespace fs = std::filesystem;

static std::string shell_quote(const std::string& s){ std::string out="'"; for(char c:s){ if(c=='\'') out+="'\\''"; else out+=c;} out+="'"; return out; }
static std::string run_cmd(const std::string& cmd){ std::string r; FILE*p=popen(cmd.c_str(),"r"); if(!p) return r; char buf[4096]; while(fgets(buf,sizeof(buf),p)) r+=buf; pclose(p); return r; }

static std::string lower_ext(const std::string& p){ std::string e=fs::path(p).extension().string(); for(auto&c:e) c=(char)std::tolower((unsigned char)c); return e; }

static bool is_image(const std::string& e){ static std::vector<std::string> v={".jpg",".jpeg",".png",".tif",".tiff",".heic",".webp",".bmp",".gif"}; for(auto&x:v) if(x==e) return true; return false; }

static long long file_size(const std::string& p){ std::error_code ec; return (long long)fs::file_size(p,ec); }

static std::string sha256_of(const std::string& p){
    std::string cmd = "sha256sum " + shell_quote(p) + " 2>/dev/null";
    std::string r = run_cmd(cmd);
    // first token
    std::istringstream iss(r);
    std::string h; iss >> h;
    return h;
}

// hamming distance between two phash hex strings of equal length
static int hamming(const std::string& a, const std::string& b){
    if(a.size()!=b.size()) return 9999;
    int d=0;
    for(size_t i=0;i<a.size();++i){
        char ca=a[i], cb=b[i];
        int va = (ca>='a')? (ca-'a'+10): (ca-'0');
        int vb = (cb>='a')? (cb-'a'+10): (cb-'0');
        int x = va ^ vb;
        for(int k=0;k<4;++k) if(x&(1<<k)) d++;
    }
    return d;
}

int main(int argc,char**argv){
    std::string inv="file_inventory.json";
    std::string meta="file_metadata.json";
    std::string out="duplicate_groups.json";
    for(int i=1;i<argc;++i){
        std::string a=argv[i];
        if(a=="--inventory"&&i+1<argc) inv=argv[++i];
        else if(a=="--metadata"&&i+1<argc) meta=argv[++i];
        else if(a=="--output"&&i+1<argc) out=argv[++i];
        else if(a=="--help"||a=="-h"){ std::cout<<"Usage: duplicate_detector --inventory file_inventory.json --metadata file_metadata.json --output duplicate_groups.json\n"; return 0; }
    }
    std::ifstream ifs(inv); if(!ifs){std::cerr<<"no inv\n";return 1;} json invj; ifs>>invj;
    json metaj; std::ifstream mfs(meta); if(mfs) mfs>>metaj;

    // map file_id->path
    std::map<std::string,std::string> id2path;
    for(auto&f: invj["files"]) id2path[f["file_id"].get<std::string>()]=f["path"].get<std::string>();

    // metadata lookup
    auto get_meta=[&](const std::string& id)->json{
        if(!metaj.is_object()||!metaj.contains("files")) return nullptr;
        for(auto&f:metaj["files"]) if(f["file_id"]==id) return f;
        return nullptr;
    };

    json groups=json::array();
    int gid=1;

    // Exact duplicates: group by size then sha256
    std::map<long long,std::vector<std::string>> bysize;
    for(auto&[id,path]:id2path) bysize[file_size(path)].push_back(id);
    for(auto&[sz,ids]:bysize){
        if(ids.size()<2||sz==0) continue;
        std::map<std::string,std::vector<std::string>> byhash;
        for(auto&id:ids){
            std::string h=sha256_of(id2path[id]);
            byhash[h].push_back(id);
        }
        for(auto&[h,grp]:byhash){
            if(grp.size()<2) continue;
            json g;
            char buf[32]; snprintf(buf,sizeof(buf),"dup_%06d",gid++);
            g["group_id"]=buf;
            g["detection_type"]="exact";
            g["matching_algorithm"]="sha256";
            g["files"]=grp;
            groups.push_back(g);
        }
    }

    // Image similarity via phash
    std::vector<std::string> img_ids;
    for(auto&[id,path]:id2path){ if(is_image(lower_ext(path))) img_ids.push_back(id); }
    if(!img_ids.empty()){
        std::string cmd="python3 tools/compute_phash.py";
        for(auto&id:img_ids) cmd+=" "+shell_quote(id2path[id]);
        std::string outstr=run_cmd(cmd);
        json phashmap=nullptr;
        try{phashmap=json::parse(outstr);}catch(...){}
        // map id->hash
        std::map<std::string,std::string> idhash;
        if(phashmap.is_object()){
            // keyed by path; reverse
            for(auto&id:img_ids){
                std::string p=id2path[id];
                if(phashmap.contains(p) && phashmap[p].is_string()) idhash[id]=phashmap[p].get<std::string>();
            }
        }
        // cluster by hamming <=8
        std::set<std::string> used;
        for(size_t i=0;i<img_ids.size();++i){
            if(used.count(img_ids[i])) continue;
            std::vector<std::string> cluster={img_ids[i]};
            used.insert(img_ids[i]);
            for(size_t j=i+1;j<img_ids.size();++j){
                if(used.count(img_ids[j])) continue;
                if(!idhash.count(img_ids[i])||!idhash.count(img_ids[j])) continue;
                if(hamming(idhash[img_ids[i]],idhash[img_ids[j]])<=8){
                    cluster.push_back(img_ids[j]); used.insert(img_ids[j]);
                }
            }
            if(cluster.size()>=2){
                json g;
                char buf[32]; snprintf(buf,sizeof(buf),"dup_%06d",gid++);
                g["group_id"]=buf;
                g["detection_type"]="similar_image";
                g["matching_algorithm"]="phash";
                g["files"]=cluster;
                groups.push_back(g);
            }
        }
    }

    // Video similarity: group by duration+resolution
    {
        std::map<std::string,std::vector<std::string>> buckets;
        for(auto&[id,path]:id2path){
            if(lower_ext(path)!=".mp4"&&lower_ext(path)!=".mov"&&lower_ext(path)!=".mkv"&&lower_ext(path)!=".avi"&&lower_ext(path)!=".webm"&&lower_ext(path)!=".m4v") continue;
            json m=get_meta(id);
            std::string key="video";
            if(m.is_object()&&m.contains("metadata")){
                auto&mm=m["metadata"];
                if(mm.contains("duration_seconds")) key+= "|"+mm["duration_seconds"].dump();
                if(mm.contains("width")) key+="|"+mm["width"].dump();
                if(mm.contains("height")) key+="|"+mm["height"].dump();
            }
            buckets[key].push_back(id);
        }
        for(auto&[k,grp]:buckets){
            if(grp.size()<2||k=="video") continue;
            json g;
            char buf[32]; snprintf(buf,sizeof(buf),"dup_%06d",gid++);
            g["group_id"]=buf;
            g["detection_type"]="similar_video";
            g["matching_algorithm"]="metadata";
            g["files"]=grp;
            groups.push_back(g);
        }
    }

    // Audio similarity: group by duration+title+artist
    {
        std::map<std::string,std::vector<std::string>> buckets;
        for(auto&[id,path]:id2path){
            std::string e=lower_ext(path);
            if(e!=".mp3"&&e!=".flac"&&e!=".wav"&&e!=".aac"&&e!=".m4a"&&e!=".ogg"&&e!=".opus") continue;
            json m=get_meta(id);
            std::string key="audio";
            if(m.is_object()&&m.contains("metadata")){
                auto&mm=m["metadata"];
                if(mm.contains("duration_seconds")) key+="|"+mm["duration_seconds"].dump();
                if(mm.contains("title")) key+="|"+mm["title"].dump();
                if(mm.contains("author")) key+="|"+mm["author"].dump();
            }
            buckets[key].push_back(id);
        }
        for(auto&[k,grp]:buckets){
            if(grp.size()<2||k=="audio") continue;
            json g;
            char buf[32]; snprintf(buf,sizeof(buf),"dup_%06d",gid++);
            g["group_id"]=buf;
            g["detection_type"]="similar_audio";
            g["matching_algorithm"]="metadata";
            g["files"]=grp;
            groups.push_back(g);
        }
    }

    json manifest;
    manifest["schema_version"]="1.0";
    manifest["tool"]="duplicate_detector";
    manifest["duplicate_groups"]=groups;
    std::ofstream ofs(out);
    ofs<<manifest.dump(2);
    std::cout<<"Found "<<groups.size()<<" duplicate groups -> "<<out<<"\n";
    return 0;
}
