#include "nix/store/sqlite.hh"
#include "nix/util/file-system.hh"

#include <gtest/gtest.h>

namespace nix {

TEST(SQLite, isCache_uses_normal_synchronous_and_wal)
{
    auto tmpDir = createTempDir();
    AutoDelete delTmpDir(tmpDir);
    auto dbPath = tmpDir / "cache.sqlite";

    SQLite db(dbPath, {.useWAL = true});
    db.isCache();

    SQLiteStmt getSync(db, "pragma synchronous;");
    {
        auto q(getSync.use());
        ASSERT_TRUE(q.next());
        // SQLite PRAGMA synchronous: 0 = OFF, 1 = NORMAL, 2 = FULL, 3 = EXTRA
        ASSERT_EQ(q.getInt(0), 1);
        ASSERT_FALSE(q.next());
    }

    SQLiteStmt getJournalMode(db, "pragma main.journal_mode;");
    {
        auto q(getJournalMode.use());
        ASSERT_TRUE(q.next());
        ASSERT_EQ(q.getStr(0), "wal");
        ASSERT_FALSE(q.next());
    }
}

} // namespace nix
