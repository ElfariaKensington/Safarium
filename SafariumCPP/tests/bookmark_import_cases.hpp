#pragma once

#include "bookmark_import.hpp"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <stdexcept>
#include <sqlite3.h>

inline void runBookmarkImportTests() {
    using namespace safarium;
    namespace fs = std::filesystem;
    auto check = [](bool ok, const char* message) {
        if (!ok) throw std::runtime_error(message);
    };
    const auto dir = fs::temp_directory_path() / ("bookmark-import-" + std::to_string(std::random_device{}()));
    check(fs::create_directory(dir), "Create isolated bookmark import fixtures");
    struct Cleanup {
        fs::path path;
        ~Cleanup() { std::error_code ec; fs::remove_all(path, ec); }
    } cleanup{dir};
    auto fixture = [&](const char* name, const std::string& text) {
        auto path = dir / name;
        std::ofstream out(path, std::ios::binary);
        out << text;
        out.close();
        check(static_cast<bool>(out), "Write bookmark import fixture");
        return path;
    };

    const auto html = fixture("Bookmarks.html", R"HTML(<!DOCTYPE NETSCAPE-Bookmark-file-1>
        <META HTTP-EQUIV="Content-Type" CONTENT="text/html; charset=UTF-8">
        <DL><p>
        <DT><A ADD_DATE="123" HREF="https://WWW.example.test:443/path/?a=1&amp;b=2#top">  A &amp; B &#x1F30D;  </A>
        <DT><A HREF="http://example.test:80/path?a=1&amp;b=2">Duplicate</A>
        <DT><A href='https://example.test/Path?a=1&amp;b=2'>Case-sensitive path</A>
        <DT><A HREF="https://www.empty.example.test"> </A>
        <DT><A HREF="https://other.example.test/"> &amp;lt; &quot;Quote&quot; &#39; &gt; </A>
        <DT><A HREF="javascript:alert(1)">Ignored</A>
        <DT><A HREF="https://">Invalid</A>
        <DT><A HREF="https://bad.example.test/a b">Invalid whitespace</A>
        <DT><A HREF="https://no.example.test:99999/">Invalid port</A>
        <!-- <A HREF="https://comment.example.test">Ignored</A> -->
        <script>const fixture = '<A HREF="https://script.example.test">Ignored</A>';</script>
        </DL><p>)HTML");
    auto imported = readImportedBookmarks(html);
    check(imported.size() == 4 && imported[0].title == "A & B 🌍" &&
          imported[0].url == "https://WWW.example.test:443/path/?a=1&b=2#top" &&
          imported[0].folder == "Bookmarks" && imported[1].title == "Case-sensitive path" &&
          imported[2].title == "empty.example.test" && imported[3].title == "&lt; \"Quote\" ' >",
          "HTML titles, entities, domain fallback, normalized dedupe and validation");
    const auto latin = fixture("Latin1.html", "<A HREF=\"https://example.test\">Caf\xE9</A>");
    auto international = readImportedBookmarks(latin);
    check(international.size() == 1 && international[0].title == "Café", "Latin1 HTML fallback");

    const auto folders = fixture("Folders.html", R"HTML(<DL><p>
        <DT><A HREF="https://example.test/a">Saved</A>
        <DT><H3 ADD_DATE="123"> reading&nbsp;LIST </H3>
        <DL><p>
            <DT><A HREF="https://example.test/a">Read</A>
            <DT><H3>Later</H3>
            <DL><p><DT><A HREF="https://example.test/b">Nested</A></DL><p>
            <DT><A HREF="https://example.test/b/">Duplicate</A>
        </DL><p>
        <DT><H3>Other</H3><DL><p><DT><A HREF="https://example.test/c">Last</A></DL>
    </DL>)HTML");
    imported = readImportedBookmarks(folders);
    check(imported.size() == 4 && imported[0].folder == "Bookmarks" &&
          imported[1].title == "Read" && imported[1].folder == "Reading List" &&
          imported[2].title == "Nested" && imported[2].folder == "Reading List" &&
          imported[3].title == "Last" && imported[3].folder == "Bookmarks",
          "HTML Reading List import scopes nested folders and deduplicates within each destination");

    const auto chromium = fixture("Bookmarks", R"JSON({"roots":{
        "bookmark_bar":{"name":"Bookmarks bar","type":"folder","children":[
          {"type":"url","name":"First","url":"https://www.example.test/a/"},
          {"type":"folder","name":"Subfolder","children":[
            {"type":"url","name":"Duplicate","url":"http://example.test/a#section"},
            {"type":"url","name":"  ","url":"https://example.test:8443/a"},
            {"type":"folder","name":"Reading List","children":[
              {"type":"url","name":"Reading","url":"http://example.test/a"}
            ]}
          ]},
          {"type":"url","name":"Ignored","url":"file:///tmp/page.html"}
        ]},
        "other":{"type":"folder","children":[{"type":"url","name":"Other","url":"https://other.example.test/b"}]},
        "synced":{"type":"folder","children":[{"type":"url","name":"Synced","url":"https://synced.example.test/"}]},
        "managed":{"type":"folder","children":[{"type":"url","url":"https://ignored.example.test"}]}
    }})JSON");
    imported = readImportedBookmarks(chromium);
    check(imported.size() == 5 && imported[0].title == "First" &&
          imported[1].title == "example.test" && imported[1].url == "https://example.test:8443/a" &&
          imported[2].title == "Reading" && imported[2].folder == "Reading List" &&
          imported[3].title == "Other" && imported[4].title == "Synced",
          "Chromium source root order, recursive folders, separate reading-list deduplication");

    check(readImportedBookmarks(dir / "missing").empty() &&
          readImportedBookmarks(fixture("broken.json", "{\"roots\":{}} trailing")).empty() &&
          readImportedBookmarks(fixture("notes.txt", "No links")).empty(),
          "Missing, malformed and link-free exports produce no bookmarks");

    fixture("AccountBookmarks", R"({"roots":{"other":{"children":[{"type":"url","url":"https://example.test/a","name":"Duplicate"},{"type":"url","url":"https://account.example.test/","name":"Account"}]}}})");
    auto database = [&](const fs::path& path, const char* sql) {
        sqlite3* db = nullptr;
        check(sqlite3_open(path.string().c_str(), &db) == SQLITE_OK, "Create profile database");
        const bool ok = sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
        sqlite3_close(db);
        check(ok, "Create profile database rows");
    };
    database(dir / "History", "CREATE TABLE urls(url TEXT,title TEXT,visit_count INTEGER,last_visit_time INTEGER,hidden INTEGER);"
             "INSERT INTO urls VALUES('https://visited.example.test/','Visited',5,13344473600000000,0),"
             "('https://hidden.example.test/','Hidden',2,13344473600000000,1),"
             "('https://','Invalid',1,13344473600000000,0);");
    auto profile = scanImportProfile(dir);
    check(profile.error.empty() && profile.bookmarks.size() == 6 && profile.history.size() == 1 &&
          profile.history[0].visitCount == 5 && profile.history[0].lastVisitedUnix == 1700000000 &&
          profile.history[0].title == "Visited", "Chromium profile reads account bookmarks and history timestamps");
    auto firefox = dir / "firefox";
    fs::create_directory(firefox);
    database(firefox / "places.sqlite", "CREATE TABLE moz_places(id INTEGER,url TEXT,title TEXT,visit_count INTEGER,last_visit_date INTEGER,hidden INTEGER);"
             "CREATE TABLE moz_bookmarks(fk INTEGER,title TEXT,type INTEGER,dateAdded INTEGER);"
             "INSERT INTO moz_places VALUES(1,'https://firefox.example.test/','Visited',3,1700000000000000,0);"
             "INSERT INTO moz_bookmarks VALUES(1,'Bookmark',1,1700000000000000);");
    auto gecko = scanImportProfile(firefox);
    check(gecko.error.empty() && gecko.bookmarks.size() == 1 && gecko.bookmarks[0].title == "Bookmark" &&
          gecko.history.size() == 1 && gecko.history[0].lastVisitedUnix == 1700000000,
          "Gecko profile reads joined bookmarks and history");
#ifdef __linux__
    {
        struct RestoreEnv {
            const char* key;
            bool present = std::getenv(key) != nullptr;
            std::string value = present ? std::getenv(key) : "";
            ~RestoreEnv() { if (present) setenv(key, value.c_str(), 1); else unsetenv(key); }
        } savedHome{"HOME"}, savedConfig{"XDG_CONFIG_HOME"};
        const auto home = dir / "home", config = dir / "config";
        const auto chrome = config / "google-chrome/Default";
        const auto geckoDir = home / ".mozilla/firefox/sample.default";
        fs::create_directories(chrome);
        fs::create_directories(geckoDir);
        fs::copy_file(chromium, chrome / "Bookmarks");
        fs::copy_file(firefox / "places.sqlite", geckoDir / "places.sqlite");
        check(setenv("HOME", home.c_str(), 1) == 0 && setenv("XDG_CONFIG_HOME", config.c_str(), 1) == 0,
              "Isolate Linux import discovery");
        auto profiles = discoverImportProfiles();
        check(profiles.size() == 2 && profiles[0].directory == chrome && profiles[1].directory == geckoDir,
              "Setup finds the Linux Chrome and Firefox profiles");
        unsetenv("XDG_CONFIG_HOME");
        fs::rename(config, home / ".config");
        profiles = discoverImportProfiles();
        check(profiles.size() == 2 && profiles[0].directory == home / ".config/google-chrome/Default",
              "Linux discovery defaults to the user configuration directory");
    }
#endif
    const std::string extID(32, 'a');
    const std::string sideID(32, 'b');
    const auto extPath = dir / "Extensions" / extID;
    fs::create_directories(extPath / "2.0_0");
    fs::create_directories(extPath / "10.0_0");
    std::ofstream(extPath / "2.0_0/manifest.json") << R"({"manifest_version":3,"name":"Old","version":"2.0"})";
    std::ofstream(extPath / "10.0_0/manifest.json") << R"({"manifest_version":2,"name":"__MSG_name__","version":"10.0"})";
    fs::create_directories(extPath / "10.0_0/_locales/en");
    std::ofstream(extPath / "10.0_0/_locales/en/messages.json") << R"({"name":{"message":"Latest"}})";
    const auto unpacked = dir / "Extensions/unpacked";
    fs::create_directories(unpacked);
    std::ofstream(unpacked / "manifest.json") << R"({"manifest_version":3,"name":"Sideloaded","version":"1.0"})";
    fixture("Preferences", std::string("{\"extensions\":{\"settings\":{\"") + sideID + "\":{\"path\":\"unpacked\"}}}}");
    InstalledExtension existing; existing.name = "Latest";
    auto extensions = scanImportProfile(dir, {existing}).extensions;
    check(extensions.size() == 2 && extensions[0].id == extID && extensions[0].name == "Latest" &&
          extensions[0].version == "10.0" && extensions[0].isAlreadyInstalled &&
          extensions[0].compatibility.kind == ExtensionCompatibility::Kind::Convertible &&
          extensions[1].id == sideID && extensions[1].storeID.empty(),
          "Chromium extension profile scans highest version, localizes name, detects existing and unpacked candidates");
    auto broken = dir / "partial";
    fs::create_directories(broken / "Extensions" / extID / "1");
    fs::copy_file(extPath / "2.0_0/manifest.json", broken / "Extensions" / extID / "1/manifest.json");
    std::ofstream(broken / "History") << "invalid database";
    auto partial = scanImportProfile(broken);
    check(!partial.error.empty() && partial.history.empty() && partial.extensions.size() == 1,
          "A damaged Chromium history does not block extension import");
    auto live = dir / "live";
    fs::create_directory(live);
    sqlite3* writer = nullptr;
    check(sqlite3_open((live / "History").string().c_str(), &writer) == SQLITE_OK &&
          sqlite3_exec(writer, "PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0;"
                      "CREATE TABLE urls(url TEXT,title TEXT,visit_count INTEGER,last_visit_time INTEGER,hidden INTEGER);"
                      "INSERT INTO urls VALUES('https://live.example.test/','Live',1,13344473600000000,0);"
                      "BEGIN IMMEDIATE; DELETE FROM urls;", nullptr, nullptr, nullptr) == SQLITE_OK,
          "Open Chromium WAL with an uncommitted edit");
    auto snapshot = scanImportProfile(live);
    sqlite3_close(writer);
    check(snapshot.error.empty() && snapshot.history.size() == 1 && snapshot.history.front().title == "Live",
          "Read only committed visits from a running browser");
#ifdef __APPLE__
    auto safari = dir / "Safari";
    fs::create_directory(safari);
    database(safari / "History.db", "CREATE TABLE history_items(id INTEGER,url TEXT,visit_count INTEGER);"
             "CREATE TABLE history_visits(history_item INTEGER,title TEXT,visit_time REAL);"
             "INSERT INTO history_items VALUES(1,'https://example.test/',3);"
             "INSERT INTO history_visits VALUES(1,'Earlier',1),(1,'Latest',721692800);");
    auto apps = dir / "Applications";
    auto plugin = apps / "Sample.app/Contents/PlugIns/Example.appex/Contents/Resources";
    fs::create_directories(plugin);
    std::ofstream(plugin / "manifest.json") << R"({"manifest_version":2,"name":"Latest","version":"1.0"})";
    auto native = apps / "Other.app/Contents/PlugIns/Example.appex/Contents/Resources";
    fs::create_directories(native);
    std::ofstream(native / "manifest.json") << R"({"manifest_version":3,"name":"Native","version":"1.0","permissions":["nativeMessaging"]})";
    auto web = scanSafariWebExtensions({apps, apps}, {existing});
    check(web.size() == 2 && web[0].fromSafariBundle && web[0].isAlreadyInstalled &&
          web[0].id.size() == 32 && web[0].id != web[1].id && web[0].storeID.empty() &&
          web[0].compatibility.kind == ExtensionCompatibility::Kind::Convertible &&
          !web[1].compatibility.isImportable(), "Discover Safari bundles, deduplicate and exclude native bridges");
    auto safariScan = scanImportProfile(safari);
    check(safariScan.error.empty() && safariScan.history.size() == 1 && safariScan.history[0].title == "Latest" &&
          safariScan.history[0].lastVisitedUnix == 1700000000, "Read Safari visit dates and latest title");
#endif
    HistoryStore history;
    check(history.mergeImported(profile.history) && history.mergeImported(profile.history), "Import history twice");
    auto entries = HistoryStore().search("visited.example.test");
    check(entries.size() == 1 && entries[0].visitCount == 5 && entries[0].lastVisitedUnix == 1700000000,
          "History imports retain visit count and timestamp without doubling on retry");
    history.removeUrl(profile.history[0].url);
}
