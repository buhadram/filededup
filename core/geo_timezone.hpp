#pragma once

#include <nlohmann/json.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace filededup {

// A validated geographic coordinate pair (decimal degrees).
struct GeoCoordinates {
    double latitude = 0.0;
    double longitude = 0.0;
};

// A UTC offset decomposed for filename suffixes ("_P7", "_N5-30").
struct GeoUtcOffset {
    bool positive = true;  // true: '+'/'P', false: '-'/'N'
    int hours = 0;
    int minutes = 0;

    // Total signed offset in seconds (sign * (hours*3600 + minutes*60)).
    [[nodiscard]] int64_t total_seconds() const {
        const int64_t magnitude =
            static_cast<int64_t>(hours) * 3600 + static_cast<int64_t>(minutes) * 60;
        return positive ? magnitude : -magnitude;
    }
};

// "_P7", "_N5-30", "_P0" rendering of an offset (see normalize in renamer).
std::string format_tz_suffix(const GeoUtcOffset& offset);

// "+07:00" rendering of an offset, for appending to stored datetimes.
std::string format_utc_offset(const GeoUtcOffset& offset);

enum class GeoOffsetStatus {
    Unique = 0,      // exactly one offset applies at the local wall time
    Ambiguous = 1,   // wall time occurs twice (DST fall-back) w/o disambiguation
    Nonexistent = 2, // wall time never occurs (DST spring-forward gap)
    Unknown = 3,     // zone/tzdata unavailable or invalid input
};

struct GeoZoneOffsetResult {
    GeoOffsetStatus status = GeoOffsetStatus::Unknown;
    std::optional<GeoUtcOffset> offset;
    std::string zone;  // IANA zone that produced the offset, when unique
};

// UTC epoch seconds from an ExifTool record's GPSDateTime
// ("2026:12:13 23:25:59Z") or GPSDateStamp + GPSTimeStamp pair.
std::optional<int64_t> gps_utc_epoch_from_exif(const nlohmann::json& exif);

// Parses an ISO 6709 coordinate string such as "+37.7749-122.4194+015.0/"
// or "+37.7749-122.4194/". Returns nullopt for malformed input, missing
// hemisphere signs, or the (0, 0) null-island sentinel.
std::optional<GeoCoordinates> parse_iso6709(const std::string& text);

// Parses a DMS coordinate ("37 deg 46' 29.40\"") or plain decimal string,
// applying a hemisphere reference ('N'/'S' for latitude, 'E'/'W' for
// longitude). Returns signed decimal degrees or nullopt when invalid.
std::optional<double> parse_coordinate_with_ref(const std::string& text, char ref);

// Validates a coordinate pair: finite, latitude in [-90, 90],
// longitude in [-180, 180], and not the (0, 0) sentinel.
bool valid_geo_coordinates(double latitude, double longitude);

// Searches an ExifTool JSON record (and optionally an ffprobe JSON record)
// for geolocation metadata, in priority order: EXIF GPS numeric/ref pairs,
// Composite:GPSPosition, XMP GPS keys, container ISO 6709 tags
// (GPSCoordinates / location), then a generic scan of remaining string
// fields for ISO 6709 syntax. Returns the first valid pair found.
std::optional<GeoCoordinates> find_geo_coordinates(const nlohmann::json& exif,
                                                   const nlohmann::json* ffprobe = nullptr);

// Offline timezone resolution: IANA zone boundary polygons (dataset file)
// plus historical offset computation from the host IANA tzdata (TZif).
class GeoTimezoneResolver {
public:
    // Loads a tzdata.txt dataset (see misc/generate_tz_boundaries.py):
    //   FILEDEDUP-TZDATA 1
    //   ZONE\t<tzid>\t<minlat> <minlon> <maxlat> <maxlon>
    //   RING\tOUTER|HOLE\t<lon>,<lat> [<lon>,<lat> ...]
    // Returns false when the file is missing or malformed.
    bool load(const std::filesystem::path& path);
    [[nodiscard]] bool loaded() const { return !zones_.empty(); }
    [[nodiscard]] std::size_t zone_count() const { return zones_.size(); }

    // All IANA zone ids whose polygons contain (lat, lon), including a
    // bounded coastal-buffer nearest-polygon fallback and, failing that,
    // the enclosing Etc/GMT ocean zone when present in the dataset.
    [[nodiscard]] std::vector<std::string> zones_at(double latitude, double longitude) const;

    // Historical UTC offset of `zone` at a local wall-clock time.
    // `gps_utc_epoch`, when present, disambiguates DST fall-back overlaps
    // (tolerance 120 s). Nonexistent local times report Nonexistent.
    [[nodiscard]] GeoZoneOffsetResult offset_at_local(
        const std::string& zone, int year, int month, int day, int hour,
        int minute, int second, std::optional<int64_t> gps_utc_epoch = std::nullopt) const;

    // Full resolution: zones_at() + offset_at_local() for each candidate.
    // Resolved only when every candidate zone yields the same offset.
    [[nodiscard]] GeoZoneOffsetResult resolve(
        double latitude, double longitude, int year, int month, int day, int hour,
        int minute, int second, std::optional<int64_t> gps_utc_epoch = std::nullopt) const;

private:
    struct Ring {
        bool hole = false;
        std::vector<std::pair<double, double>> points;  // (lon, lat)
    };
    struct Zone {
        std::string id;
        double min_lat = 0, min_lon = 0, max_lat = 0, max_lon = 0;
        std::vector<Ring> rings;
    };
    std::vector<Zone> zones_;
    // 2-degree cell index: key packs (cell_lat, cell_lon) -> zone indices.
    std::unordered_map<int64_t, std::vector<std::size_t>> grid_;
};

// Loads the offline timezone boundary dataset from the first existing
// candidate: $FILEDEDUP_TZDATA_FILE, then the executable-relative
// installed path (relative_to_bindir), then the configure-time baked
// datadir. Returns nullptr when no dataset is available (callers then
// degrade to "unknown" timezone status without failing).
std::shared_ptr<GeoTimezoneResolver> load_default_geo_timezone_resolver(
    const char* argv0, std::string_view relative_to_bindir, std::string_view baked_datadir);

}  // namespace filededup
