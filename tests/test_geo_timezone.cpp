// Unit tests for core/geo_timezone: coordinate discovery, ISO 6709/DMS
// parsing, polygon spatial lookup, and TZif historical offset/DST logic.

#include "geo_timezone.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;
using json = nlohmann::json;
using filededup::GeoCoordinates;
using filededup::GeoOffsetStatus;
using filededup::GeoTimezoneResolver;

namespace {

fs::path write_dataset(const std::string& name, const std::string& body) {
    const fs::path path = fs::temp_directory_path() / name;
    std::ofstream ofs(path);
    ofs << "FILEDEDUP-TZDATA 1\n" << body;
    return path;
}

}  // namespace

TEST(GeoParseTest, Iso6709Forms) {
    auto c = filededup::parse_iso6709("+37.7749-122.4194+015.0/");
    ASSERT_TRUE(c.has_value());
    EXPECT_NEAR(c->latitude, 37.7749, 1e-9);
    EXPECT_NEAR(c->longitude, -122.4194, 1e-9);
    c = filededup::parse_iso6709("+37.7749-122.4194/");
    ASSERT_TRUE(c.has_value());
    c = filededup::parse_iso6709("-33.8688+151.2093/");
    ASSERT_TRUE(c.has_value());
    EXPECT_NEAR(c->latitude, -33.8688, 1e-9);
    EXPECT_FALSE(filededup::parse_iso6709("+0.0+0.0/").has_value());  // Null Island
    EXPECT_FALSE(filededup::parse_iso6709("37.7749,-122.4194").has_value());
    EXPECT_FALSE(filededup::parse_iso6709("+91.0+10.0/").has_value());
}

TEST(GeoParseTest, DmsWithRef) {
    auto v = filededup::parse_coordinate_with_ref("37 deg 46' 29.40\"", 'N');
    ASSERT_TRUE(v.has_value());
    EXPECT_NEAR(*v, 37.7748333, 1e-6);
    v = filededup::parse_coordinate_with_ref("122 deg 25' 9.84\"", 'W');
    ASSERT_TRUE(v.has_value());
    EXPECT_NEAR(*v, -122.4194, 1e-6);
    v = filededup::parse_coordinate_with_ref("151.2093", 'E');
    ASSERT_TRUE(v.has_value());
    EXPECT_NEAR(*v, 151.2093, 1e-9);
    EXPECT_FALSE(filededup::parse_coordinate_with_ref("37 deg 61' 0\"", 'N').has_value());
}

TEST(GeoDiscoveryTest, ExifNumericAndRefs) {
    json exif = {{"GPSLatitude", 37.7749}, {"GPSLongitude", -122.4194}};
    auto c = filededup::find_geo_coordinates(exif);
    ASSERT_TRUE(c.has_value());
    EXPECT_NEAR(c->latitude, 37.7749, 1e-9);

    json exif_dms = {{"GPSLatitude", "37 deg 46' 29.40\""},
                    {"GPSLatitudeRef", "N"},
                    {"GPSLongitude", "122 deg 25' 9.84\""},
                    {"GPSLongitudeRef", "W"}};
    c = filededup::find_geo_coordinates(exif_dms);
    ASSERT_TRUE(c.has_value());
    EXPECT_NEAR(c->longitude, -122.4194, 1e-6);

    json sentinel = {{"GPSLatitude", 0.0}, {"GPSLongitude", 0.0}};
    EXPECT_FALSE(filededup::find_geo_coordinates(sentinel).has_value());
}

TEST(GeoDiscoveryTest, CompositeAndContainerTags) {
    json exif = {{"GPSPosition", "+37.7749-122.4194/"}};
    auto c = filededup::find_geo_coordinates(exif);
    ASSERT_TRUE(c.has_value());

    json ffprobe = {{"format", {{"tags", {{"location", "+37.7749-122.4194+015.0/"}}}}}};
    c = filededup::find_geo_coordinates(json::object(), &ffprobe);
    ASSERT_TRUE(c.has_value());
    EXPECT_NEAR(c->latitude, 37.7749, 1e-9);
}

TEST(GeoResolverTest, PolygonHoleAndOcean) {
    const fs::path path = write_dataset(
        "filededup_tz_test1.txt",
        "ZONE\tTest/North\t0 0 10 10\n"
        "RING\tOUTER\t0,0 10,0 10,10 0,10 0,0\n"
        "RING\tHOLE\t4,4 6,4 6,6 4,6 4,4\n"
        "ZONE\tTest/Inner\t4 4 6 6\n"
        "RING\tOUTER\t4,4 6,4 6,6 4,6 4,4\n"
        "ZONE\tEtc/GMT-5\t-90 60 90 90\n"
        "RING\tOUTER\t60,-90 90,-90 90,90 60,90 60,-90\n");
    GeoTimezoneResolver r;
    ASSERT_TRUE(r.load(path));
    EXPECT_EQ(r.zones_at(2.0, 2.0), std::vector<std::string>{"Test/North"});
    EXPECT_EQ(r.zones_at(5.0, 5.0), std::vector<std::string>{"Test/Inner"});
    // Ocean fallback: lon 75 -> Etc/GMT-5.
    EXPECT_EQ(r.zones_at(0.0, 75.0), std::vector<std::string>{"Etc/GMT-5"});
    // Outside everything, far from land and with no ocean zone match.
    EXPECT_TRUE(r.zones_at(-80.0, -170.0).empty());
    fs::remove(path);
}

TEST(GeoResolverTest, MalformedDatasetRejected) {
    const fs::path path = write_dataset("filededup_tz_bad.txt", "ZONE\tBroken\n");
    GeoTimezoneResolver r;
    EXPECT_FALSE(r.load(path));
    fs::remove(path);
}

TEST(GeoTzifTest, HistoricalOffsetsAndDst) {
    GeoTimezoneResolver r;  // no spatial dataset needed for offset_at_local
    // America/New_York: winter EST -5, summer EDT -4.
    auto winter = r.offset_at_local("America/New_York", 2026, 1, 15, 12, 0, 0);
    ASSERT_EQ(winter.status, GeoOffsetStatus::Unique);
    ASSERT_TRUE(winter.offset.has_value());
    EXPECT_EQ(winter.offset->total_seconds(), -5 * 3600);
    auto summer = r.offset_at_local("America/New_York", 2026, 7, 15, 12, 0, 0);
    ASSERT_EQ(summer.status, GeoOffsetStatus::Unique);
    ASSERT_TRUE(summer.offset.has_value());
    EXPECT_EQ(summer.offset->total_seconds(), -4 * 3600);

    // Fractional-hour zones.
    auto ktm = r.offset_at_local("Asia/Kathmandu", 2026, 6, 15, 12, 0, 0);
    ASSERT_EQ(ktm.status, GeoOffsetStatus::Unique);
    ASSERT_TRUE(ktm.offset.has_value());
    EXPECT_EQ(ktm.offset->total_seconds(), 5 * 3600 + 45 * 60);
    auto kolkata = r.offset_at_local("Asia/Kolkata", 2026, 6, 15, 12, 0, 0);
    ASSERT_TRUE(kolkata.offset.has_value());
    EXPECT_EQ(kolkata.offset->total_seconds(), 5 * 3600 + 30 * 60);

    // DST fall-back overlap (2026-11-01 01:30 in New York happens twice):
    // ambiguous without a GPS UTC instant...
    auto amb = r.offset_at_local("America/New_York", 2026, 11, 1, 1, 30, 0);
    EXPECT_EQ(amb.status, GeoOffsetStatus::Ambiguous);
    // ...resolved with one (01:30 EDT = 05:30 UTC -> offset -4).
    // Epoch for 2026-11-01T05:30:00Z:
    const int64_t gps_epoch = 1793511000;
    auto dis = r.offset_at_local("America/New_York", 2026, 11, 1, 1, 30, 0, gps_epoch);
    ASSERT_EQ(dis.status, GeoOffsetStatus::Unique);
    ASSERT_TRUE(dis.offset.has_value());
    EXPECT_EQ(dis.offset->total_seconds(), -4 * 3600);

    // DST spring-forward gap (2026-03-08 02:30 does not exist in New York).
    auto gap = r.offset_at_local("America/New_York", 2026, 3, 8, 2, 30, 0);
    EXPECT_EQ(gap.status, GeoOffsetStatus::Nonexistent);

    // Unknown zone degrades cleanly.
    auto unk = r.offset_at_local("No/Such_Zone", 2026, 1, 1, 0, 0, 0);
    EXPECT_EQ(unk.status, GeoOffsetStatus::Unknown);
}

TEST(GeoResolverTest, ResolveSameOffsetAgreement) {
    // Two zones sharing the same offset rules at the capture time
    // (America/New_York and America/Toronto): overlapping polygons
    // resolve uniquely; differing offsets (New York vs Chicago) do not.
    const fs::path path = write_dataset(
        "filededup_tz_test2.txt",
        "ZONE\tAmerica/New_York\t40 -75 42 -73\n"
        "RING\tOUTER\t-75,40 -73,40 -73,42 -75,42 -75,40\n"
        "ZONE\tAmerica/Toronto\t40 -75 42 -73\n"
        "RING\tOUTER\t-75,40 -73,40 -73,42 -75,42 -75,40\n"
        "ZONE\tAmerica/Chicago\t40 -75 42 -73\n"
        "RING\tOUTER\t-75,40 -73,40 -73,42 -75,42 -75,40\n");
    GeoTimezoneResolver r;
    ASSERT_TRUE(r.load(path));
    auto res = r.resolve(41.0, -74.0, 2026, 1, 15, 12, 0, 0);
    // Chicago (-6) disagrees with New York/Toronto (-5): ambiguous.
    EXPECT_EQ(res.status, GeoOffsetStatus::Ambiguous);
    fs::remove(path);

    const fs::path path2 = write_dataset(
        "filededup_tz_test3.txt",
        "ZONE\tAmerica/New_York\t40 -75 42 -73\n"
        "RING\tOUTER\t-75,40 -73,40 -73,42 -75,42 -75,40\n"
        "ZONE\tAmerica/Toronto\t40 -75 42 -73\n"
        "RING\tOUTER\t-75,40 -73,40 -73,42 -75,42 -75,40\n");
    GeoTimezoneResolver r2;
    ASSERT_TRUE(r2.load(path2));
    res = r2.resolve(41.0, -74.0, 2026, 7, 15, 12, 0, 0);
    ASSERT_EQ(res.status, GeoOffsetStatus::Unique);
    ASSERT_TRUE(res.offset.has_value());
    EXPECT_EQ(res.offset->total_seconds(), -4 * 3600);
    EXPECT_EQ(filededup::format_tz_suffix(*res.offset), "_N4");
    fs::remove(path2);
}
