// Unit tests of the online module, built into the engine's mealkit_tests (engine repo builds only; docs/ENGINE_MODULES.md "Tests").
//   mealkit_tests --only online
#include <limits>
#include <atomic>

#include "mealkit/core/SystemRegistry.h"
#include "mealkit/core/Composition.h"
#include "mealkit/core/DetMath.h"
#include "mealkit/core/Hash.h"
#include "mealkit/core/Log.h"
#include "mealkit/core/Memory.h"
#include "mealkit/core/Random.h"
#if MEALKIT_TEST_FRONT // front end (bug reports, audio): not in the Linux/macOS headless build
#include "mealkit/platform/ProcessPool.h"
#include <chrono>
#include <thread>
#endif
#include "mealkit/core/Zip.h"
#include "mealkit/jobs/Jobs.h"
#include "mealkit/core/Clock.h"
#if MEALKIT_TEST_FRONT
#include "mealkit/online/Online.h"
#include "mealkit/online/Workshop.h"
#endif
#include "mealkit/platform/Socket.h"
#include "mealkit/core/Reflect.h"
#include "mealkit/core/TextFormat.h"
#include "mealkit/platform/Input.h"
#include "mealkit/platform/Pack.h"
#include "mealkit/platform/Paths.h"

#include "TestRegistry.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

using namespace mealkit;

namespace {

#if MEALKIT_TEST_FRONT
// Achievements, stats and leaderboards without a platform (docs/DECISIONS.md 2026-12-07): the progress file is the whole store
TEST_CASE(online, progress_local) {
    const std::string dir = executableDirectory() + "/test_online_progress";
    const std::string file = dir + "/online.progress";
    removeFile(file);
    {
        online::Service s; // never init()ed: no platform, whatever backend this build has
        s.setProgressFile(file);
        TEST_CHECK(!s.achievementUnlocked("first_win"));
        TEST_CHECK(s.unlockAchievement("first_win"));
        TEST_CHECK(!s.unlockAchievement("first_win")); // only the first time
        TEST_CHECK(!s.unlockAchievement("has space") && !s.unlockAchievement(nullptr) && !s.unlockAchievement(""));
        s.setStat("kills", 7);
        s.setStat("kills", 12);
        TEST_CHECK(s.stat("kills") == 12 && s.stat("never_set") == 0);
        s.submitScore("arena", 300);
        s.submitScore("arena", 100); // lower: ignored
        s.submitScore("arena", 450);
        s.requestLeaderboard("arena", 10);
        const online::Leaderboard& board = s.leaderboard("arena");
        TEST_CHECK(board.state == online::LeaderboardState::Ready && board.entries.size() == 1 && board.ownRank == 1 &&
                   board.ownScore == 450 && board.entries[0].score == 450);
        s.requestLeaderboard("empty_board", 10);
        TEST_CHECK(s.leaderboard("empty_board").state == online::LeaderboardState::Ready &&
                   s.leaderboard("empty_board").entries.empty() && s.leaderboard("empty_board").ownRank == 0);
        TEST_CHECK(s.leaderboard("unknown").state == online::LeaderboardState::None);
    }
    {
        online::Service s; // a new run reads the file
        s.setProgressFile(file);
        TEST_CHECK(s.achievementUnlocked("first_win") && s.stat("kills") == 12);
        s.requestLeaderboard("arena", 10);
        TEST_CHECK(s.leaderboard("arena").ownScore == 450);
        // Replays, rewind and shadow runs turn it off: nothing changes
        s.setProgressEnabled(false);
        TEST_CHECK(!s.unlockAchievement("second"));
        s.setStat("kills", 99);
        s.submitScore("arena", 9999);
        s.requestLeaderboard("arena", 10);
        TEST_CHECK(!s.achievementUnlocked("second") && s.stat("kills") == 12 && s.leaderboard("arena").ownScore == 450);
    }
    removeFile(file);
}

// Workshop without a platform (docs/DECISIONS.md 2026-12-17): nothing is subscribed, a publish says why it can't start, and shutting down is harmless.
// Only checked in a build without a backend: a Steam build would log into the client
TEST_CASE(online, workshop_without_platform) {
    if (online::Service::backend() != online::Backend::None) return;
    TEST_CHECK(online::workshopSubscribed().empty());
    online::WorkshopPublish what;
    what.packFile = "does-not-exist.pak";
    std::string error;
    TEST_CHECK(!online::workshopPublish(what, error) && !error.empty());
    TEST_CHECK(online::workshopPublishResult().state == online::WorkshopPublishState::Idle);
    online::workshopShutdown();
    online::workshopShutdown();
}
#endif

} // namespace
