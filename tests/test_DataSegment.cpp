#include <atomic>
#include <catch2/catch_all.hpp>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "DataSegment.hpp"
#include "Settings.hpp"

using namespace Zest;
namespace fs = std::filesystem;

class DataSegmentFixture {
public:
    Settings settings;
    fs::path testDir;

    DataSegmentFixture() {
        testDir = fs::temp_directory_path() / ("zestdb_test_ds_" + std::to_string(reinterpret_cast<uintptr_t>(this)));
        fs::create_directories(testDir / "seg");
        settings.DbPath = testDir;
        settings.SegSize = 1024;
    }

    ~DataSegmentFixture() {
        fs::remove_all(testDir);
    }
};

TEST_CASE_METHOD(DataSegmentFixture, "DataSegment write normal", "[datasegment]") {
    DataSegment seg(settings, 1);
    unsigned long offset = seg.write("hello");
    REQUIRE(offset == 0);
    REQUIRE_FALSE(seg.isFull());
}

TEST_CASE_METHOD(DataSegmentFixture, "DataSegment write and read", "[datasegment]") {
    DataSegment seg(settings, 1);
    unsigned long offset = seg.write("hello world");
    std::string readBack = seg.read(offset, 11);
    REQUIRE(readBack == "hello world");
}

TEST_CASE_METHOD(DataSegmentFixture, "DataSegment segment full returns SegSize+1", "[datasegment]") {
    Settings smallSettings;
    smallSettings.DbPath = testDir;
    smallSettings.SegSize = 5;
    DataSegment seg(smallSettings, 1);
    unsigned long result = seg.write("123456");
    REQUIRE(result == smallSettings.SegSize + 1);
}

TEST_CASE_METHOD(DataSegmentFixture, "DataSegment write empty string", "[datasegment]") {
    DataSegment seg(settings, 1);
    unsigned long offset = seg.write("");
    REQUIRE(offset == 0);
    REQUIRE(seg.getWritePosition() == 0);
}

TEST_CASE_METHOD(DataSegmentFixture, "DataSegment isFull states", "[datasegment]") {
    Settings smallSettings;
    smallSettings.DbPath = testDir;
    smallSettings.SegSize = 5;
    DataSegment seg(smallSettings, 1);
    REQUIRE_FALSE(seg.isFull());
    seg.write("1234");
    REQUIRE_FALSE(seg.isFull());
}

TEST_CASE_METHOD(DataSegmentFixture, "DataSegment getSegmentId", "[datasegment]") {
    DataSegment seg(settings, 42);
    REQUIRE(seg.getSegmentId() == 42);
}

TEST_CASE_METHOD(DataSegmentFixture, "DataSegment read beyond EOF returns nothing instead of a truncated value", "[datasegment]") {
    DataSegment seg(settings, 1);
    unsigned long offset = seg.write("hi");
    REQUIRE(seg.read(offset, 100).empty());
}

TEST_CASE_METHOD(DataSegmentFixture, "DataSegment multiple writes", "[datasegment]") {
    DataSegment seg(settings, 1);
    unsigned long o1 = seg.write("aaa");
    unsigned long o2 = seg.write("bbb");
    unsigned long o3 = seg.write("ccc");
    REQUIRE(o1 == 0);
    REQUIRE(o2 == 3);
    REQUIRE(o3 == 6);
    REQUIRE(seg.read(o1, 3) == "aaa");
    REQUIRE(seg.read(o2, 3) == "bbb");
    REQUIRE(seg.read(o3, 3) == "ccc");
}

TEST_CASE_METHOD(DataSegmentFixture, "DataSegment resumes at the end of an existing segment", "[datasegment]") {
    {
        DataSegment seg(settings, 1);
        seg.write("data");
    }
    DataSegment seg2(settings, 1);
    REQUIRE(seg2.getWritePosition() == 4);
}

TEST_CASE_METHOD(DataSegmentFixture, "DataSegment flush with changes", "[datasegment]") {
    DataSegment seg(settings, 1);
    seg.write("test");
    REQUIRE_NOTHROW(seg.flush());
}

TEST_CASE_METHOD(DataSegmentFixture, "DataSegment flush without changes", "[datasegment]") {
    DataSegment seg(settings, 1);
    REQUIRE_NOTHROW(seg.flush());
}

TEST_CASE_METHOD(DataSegmentFixture, "DataSegment read past the end does not break later reads and writes", "[datasegment]") {
    DataSegment seg(settings, 1);
    seg.write("hello");
    seg.read(0, 100);
    REQUIRE(seg.read(0, 5) == "hello");
    unsigned long offset = seg.write("world");
    REQUIRE(offset == 5);
    REQUIRE(seg.read(offset, 5) == "world");
}

TEST_CASE_METHOD(DataSegmentFixture, "DataSegment reads values that are not in the file yet", "[datasegment]") {
    settings.SegSize = 1000000;
    const auto valueOf = [](int i) { return std::string(static_cast<size_t>(i % 700), static_cast<char>('a' + i % 26)) + std::to_string(i); };
    const fs::path file = testDir / "seg" / "1.seg";
    std::vector<unsigned long> offsets;
    {
        DataSegment seg(settings, 1);
        offsets.push_back(seg.write(valueOf(0)));
        REQUIRE(fs::file_size(file) == 0);
        REQUIRE(seg.read(offsets[0], 1) == "0");

        // Each value is read right after it is written, then all of them, on both sides of what is in the file
        for (int i = 1; i < 1000; i++) {
            offsets.push_back(seg.write(valueOf(i)));
            REQUIRE(seg.read(offsets.back(), static_cast<unsigned int>(valueOf(i).size())) == valueOf(i));
        }
        REQUIRE(fs::file_size(file) > 0);
        REQUIRE(fs::file_size(file) < seg.getWritePosition());
        for (int i = 0; i < 1000; i++) {
            REQUIRE(seg.read(offsets[static_cast<size_t>(i)], static_cast<unsigned int>(valueOf(i).size())) == valueOf(i));
        }
        REQUIRE(seg.read(offsets.back(), 10000).empty());
        REQUIRE(seg.read(offsets.front(), 999999).empty());
        REQUIRE(seg.read(seg.getWritePosition() + 5, 1).empty());

        REQUIRE(seg.flush());
        REQUIRE(fs::file_size(file) == seg.getWritePosition());
        offsets.push_back(seg.write("last")); // written when the segment closes
    }
    DataSegment seg(settings, 1);
    for (int i = 0; i < 1000; i++) {
        REQUIRE(seg.read(offsets[static_cast<size_t>(i)], static_cast<unsigned int>(valueOf(i).size())) == valueOf(i));
    }
    REQUIRE(seg.read(offsets.back(), 4) == "last");
}

TEST_CASE_METHOD(DataSegmentFixture, "DataSegment is read by several threads while it is written", "[datasegment]") {
    settings.SegSize = 1000000;
    DataSegment seg(settings, 1);
    std::atomic<int> written{ 0 };
    std::atomic<int> wrong{ 0 };
    const auto valueOf = [](int i) { return std::to_string(1000000 + i) + std::string(43, 'x'); }; // 50 bytes each
    std::vector<std::thread> readers;
    for (int t = 0; t < 4; t++) {
        readers.emplace_back([&, t] {
            for (int i = t; written.load() < 10000; i += 7) {
                const int count = written.load();
                if (count == 0) {
                    continue;
                }
                const int k = i % 2 == 0 ? count - 1 : i % count; // the newest value, or an older one
                wrong += seg.read(static_cast<unsigned long>(k) * 50, 50) != valueOf(k);
            }
        });
    }
    for (int i = 0; i < 10000; i++) {
        seg.write(valueOf(i));
        written = i + 1;
    }
    for (std::thread& reader : readers) {
        reader.join();
    }
    REQUIRE(wrong == 0);
}
