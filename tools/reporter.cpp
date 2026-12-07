#include "json.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

using json = nlohmann::json;

static size_t arrsize(const json&j,const char*k){ if(j.is_object()&&j.contains(k)&&j[k].is_array()) return j[k].size(); return 0; }

int main(int argc,char**argv){
    std::string inv="file_inventory.json", meta="file_metadata.json", groups="duplicate_groups.json";
    std::string recs="duplicate_recommendations.json", ops="file_operations.json", ren="rename_operations.json";
    for(int i=1;i<argc;++i){
        std::string a=argv[i];
        if(a=="--inventory"&&i+1<argc) inv=argv[++i];
        else if(a=="--metadata"&&i+1<argc) meta=argv[++i];
        else if(a=="--groups"&&i+1<argc) groups=argv[++i];
        else if(a=="--recommendations"&&i+1<argc) recs=argv[++i];
        else if(a=="--operations"&&i+1<argc) ops=argv[++i];
        else if(a=="--renames"&&i+1<argc) ren=argv[++i];
        else if(a=="--help"||a=="-h"){ std::cout<<"Usage: reporter --inventory ... --metadata ... --groups ... --recommendations ... --operations ... --renames ...\n"; return 0; }
    }
    auto load=[&](const std::string&p){ std::ifstream f(p); json j; if(f) f>>j; return j; };
    json I=load(inv), M=load(meta), G=load(groups), R=load(recs), O=load(ops), N=load(ren);

    size_t files_scanned = arrsize(I,"files");
    size_t exact_groups=0, similar_groups=0;
    if(G.is_object()&&G.contains("duplicate_groups")) for(auto&g:G["duplicate_groups"]){
        if(g.value("detection_type","")=="exact") exact_groups++; else similar_groups++;
    }
    size_t dup_candidates=0;
    if(R.is_object()&&R.contains("recommendations")) for(auto&r:R["recommendations"]){
        if(r.contains("move_file_ids")) dup_candidates += r["move_file_ids"].size();
    }
    size_t zero_byte=0;
    if(I.is_object()&&I.contains("files")) for(auto&f:I["files"]) if(f.value("size_bytes",0)==0) zero_byte++;
    size_t renamed=0, no_date=0;
    if(N.is_object()&&N.contains("operations")) for(auto&o:N["operations"]){
        if(o.value("status","")=="renamed") renamed++;
        if(o.value("status","")=="skipped") no_date++;
    }
    size_t moved=0, errors=0;
    if(O.is_object()&&O.contains("operations")) for(auto&o:O["operations"]){
        if(o.value("status","")=="moved") moved++;
        if(o.value("status","")=="failed") errors++;
    }
    size_t manual_review=0;
    if(R.is_object()&&R.contains("recommendations")) for(auto&r:R["recommendations"]){
        if(r.value("decision","")=="REVIEW") manual_review++;
    }

    std::cout<<"FILE MANAGEMENT SUMMARY\n";
    std::cout<<"=======================\n";
    std::cout<<"Total files scanned:          "<<files_scanned<<"\n";
    std::cout<<"Exact duplicate groups:       "<<exact_groups<<"\n";
    std::cout<<"Similar media groups:         "<<similar_groups<<"\n";
    std::cout<<"Duplicate files identified:   "<<dup_candidates<<"\n";
    std::cout<<"Zero-byte files:              "<<zero_byte<<"\n";
    std::cout<<"Files renamed:                "<<renamed<<"\n";
    std::cout<<"Files without date metadata:  "<<no_date<<"\n";
    std::cout<<"Files moved to review:        "<<moved<<"\n";
    std::cout<<"Manual review required:       "<<manual_review<<"\n";
    std::cout<<"Operation errors:             "<<errors<<"\n";
    return 0;
}
