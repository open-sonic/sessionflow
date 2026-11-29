#include "library/library_index.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

using namespace sessionflow;

namespace
{

LibraryEntry sample(std::string name)
{
    return {.path = "samples/" + name + ".wav", .name = name, .durationSeconds = 1.5, .sampleRate = 44100.0};
}

std::vector<std::string> names(const std::optional<std::vector<LibraryEntry>>& entries)
{
    REQUIRE(entries);
    std::vector<std::string> result;
    for (const LibraryEntry& entry : *entries)
    {
        result.push_back(entry.name);
    }
    return result;
}

struct TemporaryFile
{
    std::filesystem::path path;

    TemporaryFile()
    {
        std::random_device random;
        const std::filesystem::path directory =
            std::filesystem::temp_directory_path() /
            ("sessionflow_library_" + std::to_string(random()) + "_" + std::to_string(random()));
        std::filesystem::create_directories(directory);
        path = directory / "index.db";
    }

    ~TemporaryFile()
    {
        // The directory also holds SQLite's -wal and -shm files.
        std::error_code error;
        std::filesystem::remove_all(path.parent_path(), error);
    }

    TemporaryFile(const TemporaryFile&) = delete;
    TemporaryFile& operator=(const TemporaryFile&) = delete;
};

} // namespace

TEST_CASE("entries are found by any part of their name, ignoring case")
{
    std::optional<LibraryIndex> index = LibraryIndex::openInMemory();
    REQUIRE(index);
    const std::vector<LibraryEntry> entries{sample("Kick Hard"), sample("808 kick"), sample("Snare"),
                                            sample("Hat open")};
    REQUIRE(index->put(entries));

    CHECK(names(index->search("KICK")) == std::vector<std::string>{"808 kick", "Kick Hard"});
    CHECK(names(index->search("ar")) == std::vector<std::string>{"Kick Hard", "Snare"});
    CHECK(names(index->search("")) == std::vector<std::string>{"808 kick", "Hat open", "Kick Hard", "Snare"});
    CHECK(names(index->search("clap")).empty());
}

TEST_CASE("every word of the search must match")
{
    std::optional<LibraryIndex> index = LibraryIndex::openInMemory();
    REQUIRE(index);
    const std::vector<LibraryEntry> entries{sample("Kick Hard"), sample("Kick Soft"), sample("Snare Hard")};
    REQUIRE(index->put(entries));

    CHECK(names(index->search("  hard   kick ")) == std::vector<std::string>{"Kick Hard"});
}

TEST_CASE("LIKE wildcards in a search are taken literally")
{
    std::optional<LibraryIndex> index = LibraryIndex::openInMemory();
    REQUIRE(index);
    const std::vector<LibraryEntry> entries{sample("100% wet"), sample("100 dry"), sample("pad_a"), sample("pada")};
    REQUIRE(index->put(entries));

    CHECK(names(index->search("100%")) == std::vector<std::string>{"100% wet"});
    CHECK(names(index->search("d_a")) == std::vector<std::string>{"pad_a"});
}

TEST_CASE("a search can be limited to one kind and a number of results")
{
    std::optional<LibraryIndex> index = LibraryIndex::openInMemory();
    REQUIRE(index);
    const std::vector<LibraryEntry> entries{
        sample("Bass one"),
        sample("Bass two"),
        {.path = "C:/Plugins/Bass.vst3", .name = "Bass synth", .kind = LibraryEntryKind::Plugin},
    };
    REQUIRE(index->put(entries));

    CHECK(names(index->search("bass", LibraryEntryKind::Plugin)) == std::vector<std::string>{"Bass synth"});
    CHECK(names(index->search("bass", std::nullopt, 2)) == std::vector<std::string>{"Bass one", "Bass synth"});
}

TEST_CASE("entries keep their fields and tags")
{
    std::optional<LibraryIndex> index = LibraryIndex::openInMemory();
    REQUIRE(index);
    const LibraryEntry kick{.path = std::filesystem::path(u8"Drums/Kick ä.wav"),
                            .name = "Kick ä",
                            .durationSeconds = 0.25,
                            .sampleRate = 48000.0,
                            .tags = {"808", "drums", "punchy"}};
    const LibraryEntry preset{.path = "presets/lead.fxp", .name = "Lead", .kind = LibraryEntryKind::Preset};
    REQUIRE(index->put(std::vector{kick, preset}));

    CHECK(index->search("kick") == std::vector{kick});
    CHECK(index->search("lead") == std::vector{preset});
}

TEST_CASE("putting an entry with a known path replaces it")
{
    std::optional<LibraryIndex> index = LibraryIndex::openInMemory();
    REQUIRE(index);
    LibraryEntry entry = sample("Loop");
    entry.tags = {"old"};
    REQUIRE(index->put(std::vector{entry}));

    entry.name = "Loop 120";
    entry.tags = {"new", "tempo"};
    REQUIRE(index->put(std::vector{entry}));

    CHECK(index->size() == 1);
    CHECK(index->search("loop") == std::vector{entry});
}

TEST_CASE("removed entries are gone with their tags")
{
    std::optional<LibraryIndex> index = LibraryIndex::openInMemory();
    REQUIRE(index);
    LibraryEntry entry = sample("Clap");
    entry.tags = {"drums"};
    REQUIRE(index->put(std::vector{entry, sample("Rim")}));

    REQUIRE(index->remove(entry.path));
    REQUIRE(index->put(std::vector{sample("Clap")}));

    CHECK(index->size() == 2);
    const std::optional<std::vector<LibraryEntry>> claps = index->search("clap");
    REQUIRE(claps);
    REQUIRE(claps->size() == 1);
    CHECK(claps->front().tags.empty());
}

TEST_CASE("an index file keeps its entries")
{
    const TemporaryFile file;
    {
        std::optional<LibraryIndex> index = LibraryIndex::open(file.path);
        REQUIRE(index);
        REQUIRE(index->put(std::vector{sample("Kick")}));
    }

    std::optional<LibraryIndex> reopened = LibraryIndex::open(file.path);
    REQUIRE(reopened);
    CHECK(names(reopened->search("kick")) == std::vector<std::string>{"Kick"});
}

TEST_CASE("removing an entry deletes its tags from the file")
{
    const TemporaryFile file;
    {
        std::optional<LibraryIndex> index = LibraryIndex::open(file.path);
        REQUIRE(index);
        LibraryEntry entry = sample("Clap");
        entry.tags = {"drums", "short"};
        REQUIRE(index->put(std::vector{entry}));
        REQUIRE(index->remove(entry.path));
    }

    std::optional<Database> database = Database::open(file.path);
    REQUIRE(database);
    CHECK(database->queryInteger("SELECT COUNT(*) FROM tags") == 0);
}

TEST_CASE("files that aren't an index are not opened")
{
    const TemporaryFile file;

    SECTION("another SQLite database")
    {
        std::optional<Database> database = Database::open(file.path);
        REQUIRE(database);
        REQUIRE(database->execute("CREATE TABLE songs (title TEXT)"));
    }

    SECTION("an index from a newer version")
    {
        std::optional<Database> database = Database::open(file.path);
        REQUIRE(database);
        REQUIRE(database->execute("PRAGMA user_version = 99"));
    }

    SECTION("another SQLite database with the same version")
    {
        std::optional<Database> database = Database::open(file.path);
        REQUIRE(database);
        REQUIRE(database->execute("CREATE TABLE songs (title TEXT); PRAGMA user_version = 1"));
    }

    SECTION("a few bytes of text")
    {
        std::ofstream(file.path) << "hello";
    }

    SECTION("not SQLite at all")
    {
        std::ofstream(file.path) << "not a database, but long enough to look like a header to SQLite.......";
    }

    CHECK_FALSE(LibraryIndex::open(file.path));
}

TEST_CASE("tags come back sorted and without duplicates")
{
    std::optional<LibraryIndex> index = LibraryIndex::openInMemory();
    REQUIRE(index);
    LibraryEntry entry = sample("Kick");
    entry.tags = {"punchy", "808", "punchy"};
    REQUIRE(index->put(std::vector{entry}));

    entry.tags = {"808", "punchy"};
    CHECK(index->search("kick") == std::vector{entry});
}

TEST_CASE("a tag that could not be read back fails the put")
{
    std::optional<LibraryIndex> index = LibraryIndex::openInMemory();
    REQUIRE(index);
    LibraryEntry entry = sample("Kick");
    entry.tags = {GENERATE(std::string(), std::string("a\x1F") + "b")};

    CHECK_FALSE(index->put(std::vector{sample("Snare"), entry}));
    CHECK_FALSE(index->lastError().empty());
    CHECK(index->size() == 0);
    CHECK(index->lastError().empty());
    CHECK(index->put(std::vector{sample("Snare")}));
}

TEST_CASE("a failed search is not an empty result")
{
    std::optional<LibraryIndex> index = LibraryIndex::openInMemory();
    REQUIRE(index);
    REQUIRE(index->put(std::vector{sample("Kick")}));

    CHECK_FALSE(index->search(std::string(60'000, 'a')));
    CHECK_FALSE(index->lastError().empty());

    std::string manyWords;
    for (int word = 0; word < 2000; ++word)
    {
        manyWords += "kick ";
    }
    CHECK(names(index->search(manyWords)) == std::vector<std::string>{"Kick"});
    CHECK(index->lastError().empty());
}

TEST_CASE("a failed commit ends the transaction")
{
    const TemporaryFile file;
    std::optional<Database> writer = Database::open(file.path);
    REQUIRE(writer);
    REQUIRE(writer->execute("PRAGMA busy_timeout = 0; CREATE TABLE numbers (value INTEGER);"
                            "INSERT INTO numbers VALUES (1), (2)"));
    std::optional<Database> reader = Database::open(file.path);
    REQUIRE(reader);
    {
        // Without WAL a commit can't get past a reader.
        std::optional<Statement> reading = reader->prepare("SELECT value FROM numbers");
        REQUIRE(reading);
        REQUIRE(reading->step() == Statement::StepResult::Row);

        Transaction transaction(*writer);
        REQUIRE(transaction.isOpen());
        REQUIRE(writer->execute("INSERT INTO numbers VALUES (3)"));
        CHECK_FALSE(transaction.commit());
    }
    CHECK_FALSE(writer->lastError().empty());
    CHECK(writer->queryInteger("SELECT COUNT(*) FROM numbers") == 2);

    Transaction transaction(*writer);
    REQUIRE(transaction.isOpen());
    REQUIRE(writer->execute("INSERT INTO numbers VALUES (3)"));
    CHECK(transaction.commit());
    CHECK(reader->queryInteger("SELECT COUNT(*) FROM numbers") == 3);
}

TEST_CASE("searches don't wait for another connection that is writing")
{
    const TemporaryFile file;
    std::optional<LibraryIndex> index = LibraryIndex::open(file.path);
    REQUIRE(index);
    REQUIRE(index->put(std::vector{sample("Kick")}));
    std::optional<Database> writer = Database::open(file.path);
    REQUIRE(writer);
    Transaction transaction(*writer);
    REQUIRE(transaction.isOpen());
    REQUIRE(writer->execute("DELETE FROM entries"));

    CHECK(names(index->search("kick")) == std::vector<std::string>{"Kick"});
    CHECK(LibraryIndex::open(file.path));
}

TEST_CASE("threads with their own connections lose no entries")
{
    const TemporaryFile file;
    constexpr int s_threadCount = 3;
    constexpr int s_putsPerThread = 50;
    std::atomic<int> failures = 0;
    std::vector<std::thread> threads;
    for (int thread = 0; thread < s_threadCount; ++thread)
    {
        threads.emplace_back(
            [&, thread]
            {
                // Opened here, so creating the file races too.
                std::optional<LibraryIndex> index = LibraryIndex::open(file.path);
                if (!index)
                {
                    failures += s_putsPerThread;
                    return;
                }
                for (int number = 0; number < s_putsPerThread; ++number)
                {
                    const LibraryEntry entry = sample(std::to_string(thread) + "-" + std::to_string(number));
                    if (!index->put(std::vector{entry}) || !index->search("1"))
                    {
                        ++failures;
                    }
                }
            });
    }
    for (std::thread& thread : threads)
    {
        thread.join();
    }

    CHECK(failures == 0);
    std::optional<LibraryIndex> index = LibraryIndex::open(file.path);
    REQUIRE(index);
    CHECK(index->size() == s_threadCount * s_putsPerThread);
}

TEST_CASE("a database can be closed before its statements")
{
    const TemporaryFile file;
    {
        std::optional<Database> database = Database::open(file.path);
        REQUIRE(database);
        REQUIRE(database->execute("CREATE TABLE numbers (value INTEGER)"));
        std::optional<Statement> statement = database->prepare("SELECT value FROM numbers");
        REQUIRE(statement);
        REQUIRE(statement->step() == Statement::StepResult::Done);
        database.reset();
    }
    // Windows refuses to delete a file that a leaked connection still holds open.
    std::error_code error;
    CHECK(std::filesystem::remove(file.path, error));
}

TEST_CASE("100k entries are searched by name in under 50 ms")
{
    std::optional<LibraryIndex> index = LibraryIndex::openInMemory();
    REQUIRE(index);
    std::vector<LibraryEntry> entries;
    constexpr std::size_t s_count = 100'000;
    entries.reserve(s_count);
    for (std::size_t number = 0; number < s_count; ++number)
    {
        const char* kind = number % 3 == 0 ? "Kick" : number % 3 == 1 ? "Snare" : "Hat";
        entries.push_back(sample(std::string(kind) + " " + std::to_string(number)));
    }
    REQUIRE(index->put(entries));

    const auto searchTime = [&](std::string_view text, std::size_t expected)
    {
        const auto start = std::chrono::steady_clock::now();
        const std::optional<std::vector<LibraryEntry>> found = index->search(text);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        REQUIRE(found);
        CHECK(found->size() == expected);
        return std::chrono::duration_cast<std::chrono::milliseconds>(elapsed);
    };

    // A common word stops after the first page, a rare one scans everything.
    const std::chrono::milliseconds common = searchTime("kick", 200);
    const std::chrono::milliseconds rare = searchTime("99999", 1);
    INFO("common " << common.count() << " ms, rare " << rare.count() << " ms");
#ifdef NDEBUG
    CHECK(common.count() < 50);
    CHECK(rare.count() < 50);
#endif
}
