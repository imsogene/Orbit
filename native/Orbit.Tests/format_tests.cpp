// The Python app's size, count and age wording (values printed by driver_updater.py's own functions).
#include "test.h"

#include "orbit/format.h"
#include "orbit/undo.h"

using namespace orbit;

TEST(format_sizes_match_python) {
    const struct {
        std::int64_t n;
        const char *disk, *bytes;
    } cases[] = {
        {0, "0 B", "0 B"},
        {5, "5 B", "5 B"},
        {1023, "1023 B", "1023 B"},
        {1024, "1.0 KB", "1 KB"},
        {1536, "1.5 KB", "2 KB"},
        {1048575, "1,024 KB", "1024 KB"},
        {1048576, "1.0 MB", "1.0 MB"},
        {123456789, "118 MB", "117.7 MB"},
        {106300440576LL, "99.0 GB", "99.0 GB"},
        {107374182400LL, "100 GB", "100.0 GB"},
        {132559870623744LL, "121 TB", "120.6 TB"},
        {5497558138880LL, "5.0 TB", "5.0 TB"},
    };
    for (const auto& c : cases) {
        CHECK_EQ(fmt_disk(c.n), std::string(c.disk));
        CHECK_EQ(fmt_bytes(static_cast<double>(c.n)), std::string(c.bytes));
    }
    CHECK_EQ(fmt_clean_size(0), std::string("Zero KB"));
    CHECK_EQ(fmt_clean_size(1048576), std::string("1.0 MB"));
}

TEST(format_counts_and_ages_match_python) {
    CHECK_EQ(plural(1, "file"), std::string("1 file"));
    CHECK_EQ(plural(12345, "file"), std::string("12,345 files"));
    CHECK_EQ(plural(0, "file"), std::string("0 files"));
    CHECK_EQ(commas(-1234567), std::string("-1,234,567"));
    const struct {
        double d;
        const char* s;
    } ages[] = {{0, "today"},          {0.5, "today"},          {1.5, "yesterday"},     {2, "2 days ago"},
                {59.9, "59 days ago"}, {60, "2 months ago"},    {400, "13 months ago"}, {729, "24 months ago"},
                {730, "2 years ago"},  {3650, "10 years ago"}};
    for (const auto& a : ages) CHECK_EQ(fmt_age(a.d), std::string(a.s));
}

TEST(format_commonpath_and_keys) {
    CHECK(commonpath({L"C:\\a\\b\\c", L"C:\\A\\b\\d"}) == L"C:\\a\\b");
    CHECK(commonpath({L"C:/x/y", L"c:\\x\\y\\z"}) == L"C:\\x\\y");
    CHECK(commonpath({L"C:\\a\\.\\b", L"C:\\a\\b"}) == L"C:\\a\\b");
    bool threw = false;
    try {
        commonpath({L"C:\\a", L"D:\\a"});
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);
    Json it = Json::parse(R"({"label": "Temp", "paths": ["C:\\Temp\\A\\x.txt", "C:\\Temp\\A\\y.txt"]})");
    CHECK(clean_item_where(it) == L"C:\\Temp\\A");
    CHECK_EQ(clean_item_key(it), std::string("c:\\temp\\a\\x.txt"));
    Json bin = Json::parse(R"({"label": "Recycle Bin on C", "paths": [], "drive": "C:\\"})");
    CHECK(clean_item_where(bin) == L"C:\\$Recycle.Bin");
    CHECK_EQ(clean_item_key(bin), std::string("bin:c:\\"));
    CHECK_EQ(clean_item_key(Json::parse(R"({"label": "X"})")), std::string("label:X"));
}

TEST(undo_picks_the_newest_undoable_change) {
    Json h = Json::parse(R"([
        {"t": 1, "title": "a", "undo": {"type": "recycle", "path": "C:\\x"}, "undone": false},
        {"t": 2, "title": "b", "undo": {"type": "restore"}, "undone": false},
        {"t": 3, "title": "c", "undo": null, "undone": false},
        {"t": 4, "title": "d", "undo": {"type": "recycle", "path": "C:\\y"}, "undone": true}
    ])");
    CHECK_EQ(last_undoable(h)["title"].get<std::string>(), std::string("a"));
    CHECK(last_undoable(Json::array()).is_null());
    CHECK_EQ(undo_label("recycle_many"), std::string("Restore them from the Recycle Bin"));
    CHECK(undo_supported("startup") && undo_supported("task") && !undo_supported("plan"));
    auto r = undo_history_worker(Json::parse(R"({"undo": {"type": "plan"}})"));
    CHECK(!r.first);
}
