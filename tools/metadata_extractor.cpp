#include "json.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <map>
#include <cstdio>
#include <cstdlib>
#include <cctype>

using json = nlohmann::json;
namespace fs = std::filesystem;

static std::string shell_quote(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
}

static std::string run_cmd(const std::string& cmd) {
    std::string result;
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) return result;
    char buf[4096];
    while (fgets(buf, sizeof(buf), p)) result += buf;
    pclose(p);
    return result;
}

static std::string lower_ext(const std::string& p) {
    std::string e = fs::path(p).extension().string();
    for (auto& c : e) c = (char)std::tolower((unsigned char)c);
    return e;
}

static bool in_set(const std::string& e, const std::vector<std::string>& v) {
    for (auto& x : v) if (x == e) return true;
    return false;
}

static json get_field(const json& o, const std::vector<std::string>& keys) {
    if (!o.is_object()) return nullptr;
    for (auto& k : keys) {
        if (o.contains(k)) return o[k];
    }
    return nullptr;
}

int main(int argc, char** argv) {
    std::string input = "file_inventory.json";
    std::string out = "file_metadata.json";
    bool input_provided = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--input" && i + 1 < argc) { input = argv[++i]; input_provided = true; }
        else if ((a == "--output" || a == "--out") && i + 1 < argc) out = argv[++i];
        else if (a == "--help" || a == "-h") {
            std::cout << "Usage: metadata_extractor --input file_inventory.json --output file_metadata.json\n";
            return 0;
        }
    }

    if (!input_provided) {
        std::cout << "No --input provided; using default input file: " << input << "\n";
    }
    std::ifstream ifs(input);
    if (!ifs) { std::cerr << "Cannot open " << input << "\n"; return 1; }
    json inv; ifs >> inv;

    static const std::vector<std::string> img_ext = {".jpg",".jpeg",".png",".tif",".tiff",".heic",".webp",".bmp",".gif"};
    static const std::vector<std::string> vid_ext = {".mp4",".mov",".mkv",".avi",".webm",".m4v"};
    static const std::vector<std::string> aud_ext = {".mp3",".flac",".wav",".aac",".m4a",".ogg",".opus"};
    static const std::vector<std::string> doc_ext = {".pdf",".doc",".docx",".txt",".rtf"};

    std::string argfile = "/tmp/filededup_exif_args.txt";
    {
        std::ofstream af(argfile);
        for (auto& f : inv["files"]) af << f["path"].get<std::string>() << "\n";
    }
    std::string cmd = "timeout 590 exiftool -j -n -@ " + shell_quote(argfile) + " 2>/dev/null";
    std::string outstr = run_cmd(cmd);
    json exif_arr = json::array();
    try { exif_arr = json::parse(outstr); } catch (...) {}
    std::map<std::string,json> exif_map;
    if (exif_arr.is_array()) {
        for (auto& r : exif_arr) {
            if (r.is_object() && r.contains("SourceFile")) exif_map[r["SourceFile"].get<std::string>()] = r;
        }
    }

    json files = json::array();
    size_t total = inv["files"].size();
    size_t done = 0;
    for (auto& f : inv["files"]) {
        std::string path = f["path"].get<std::string>();
        std::string ext = lower_ext(path);
        std::string category = "other";
        if (in_set(ext, img_ext)) category = "image";
        else if (in_set(ext, vid_ext)) category = "video";
        else if (in_set(ext, aud_ext)) category = "audio";
        else if (in_set(ext, doc_ext)) category = "document";

        json rec;
        rec["file_id"] = f["file_id"];
        rec["path"] = path;
        rec["category"] = category;

        json raw = nullptr;
        auto it = exif_map.find(path);
        if (it != exif_map.end()) raw = it->second;
        rec["exif"] = raw;

        json meta = json::object();
        if (raw.is_object()) {
            auto w = get_field(raw, {"ImageWidth","ExifImageWidth"});
            auto h = get_field(raw, {"ImageHeight","ExifImageHeight"});
            if (!w.is_null()) meta["width"] = w;
            if (!h.is_null()) meta["height"] = h;
            auto dto = get_field(raw, {"DateTimeOriginal"});
            if (!dto.is_null()) meta["date_time_original"] = dto;
            auto make = get_field(raw, {"Make"});
            if (!make.is_null()) meta["make"] = make;
            auto model = get_field(raw, {"Model"});
            if (!model.is_null()) meta["model"] = model;
            auto dur = get_field(raw, {"Duration"});
            if (!dur.is_null()) meta["duration"] = dur;
            auto title = get_field(raw, {"Title"});
            if (!title.is_null()) meta["title"] = title;
            auto author = get_field(raw, {"Author","Creator"});
            if (!author.is_null()) meta["author"] = author;
        }

        if (category == "video" || category == "audio") {
            std::string ffcmd = "timeout 60 ffprobe -v quiet -print_format json -show_format -show_streams " + shell_quote(path) + " 2>/dev/null";
            std::string ffout = run_cmd(ffcmd);
            json ff = nullptr;
            try { ff = json::parse(ffout); } catch (...) {}
            rec["ffprobe"] = ff;
            if (ff.is_object()) {
                if (ff.contains("format") && ff["format"].contains("duration"))
                    meta["duration_seconds"] = ff["format"]["duration"];
                if (ff.contains("streams") && ff["streams"].is_array()) {
                    for (auto& s : ff["streams"]) {
                        if (s.value("codec_type","") == "video") {
                            if (s.contains("width")) meta["width"] = s["width"];
                            if (s.contains("height")) meta["height"] = s["height"];
                            if (s.contains("codec_name")) meta["video_codec"] = s["codec_name"];
                            if (s.contains("r_frame_rate")) meta["frame_rate"] = s["r_frame_rate"];
                        }
                        if (s.value("codec_type","") == "audio") {
                            if (s.contains("codec_name")) meta["audio_codec"] = s["codec_name"];
                            if (s.contains("bit_rate")) meta["audio_bitrate"] = s["bit_rate"];
                            if (s.contains("sample_rate")) meta["sample_rate"] = s["sample_rate"];
                        }
                    }
                }
            }
        }

        rec["metadata"] = meta;
        files.push_back(rec);
        if (++done % 1000 == 0) {
            std::cerr << "Processed " << done << " / " << total << "\n";
        }
    }

    json manifest;
    manifest["schema_version"] = "1.0";
    manifest["tool"] = "metadata_extractor";
    manifest["files"] = files;
    std::ofstream ofs(out);
    ofs << manifest.dump(2);
    std::cout << "Extracted metadata for " << files.size() << " files -> " << out << "\n";
    return 0;
}
