#include "nix/store/build/worker.hh"
#include "nix/store/build/substitution-goal.hh"
#include "nix/store/nar-info.hh"
#include "nix/util/finally.hh"
#include "nix/util/signals.hh"
#include "nix/store/globals.hh"

#include <coroutine>

#include <nlohmann/json.hpp>

namespace nix {

PathSubstitutionGoal::PathSubstitutionGoal(
    const StorePath & storePath,
    Worker & worker,
    bool pathRequired,
    RepairFlag repair,
    std::optional<ContentAddress> ca)
    : Goal(worker, init())
    , storePath(storePath)
    , pathRequired(pathRequired)
    , repair(repair)
    , ca(ca)
{
    name = fmt("substitution of '%s'", worker.store.printStorePath(this->storePath));
    trace("created");
    maintainExpectedSubstitutions = std::make_unique<MaintainCount<uint64_t>>(worker.expectedSubstitutions);
}

PathSubstitutionGoal::~PathSubstitutionGoal()
{
    cleanup();
}

Goal::Done PathSubstitutionGoal::doneFailure(ExitCode result, BuildResult::Failure failure)
{
    auto res = Goal::doneFailure(result, std::move(failure));

    logger->result(
        getCurActivity(),
        resBuildResult,
        nlohmann::json(KeyedBuildResult(buildResult, DerivedPath::Opaque{storePath})));

    return res;
}

/**
 * Fetch the object of the Git source path `path` as a NAR from the first
 * substituter that serves it, into a store that verifies it by Git ID. A
 * substituter's failure, including a NAR of another object, is a warning: the
 * next one is tried, as for ordinary paths.
 */
static bool fetchGitSourceNar(Worker & worker, const StorePath & path, RepairFlag repair)
{
    if (!worker.store.acceptsGitSourceNars())
        return false;
    for (const auto & sub : worker.getSubstituters()) {
        try {
            if (!sub->hasGitSourceNar(path))
                continue;
            Activity act(
                *logger,
                lvlInfo,
                actUnknown,
                fmt("fetching Git object '%s' from '%s'",
                    worker.store.printStorePath(path),
                    sub->config.getHumanReadableURI()));
            auto source = sinkToSource([&](Sink & sink) { sub->gitSourceNarFromPath(path, sink); });
            worker.store.addGitSourceFromNar(path, *source, sub->config.getHumanReadableURI(), repair);
            return true;
        } catch (Error & e) {
            logWarning(e.info());
        }
    }
    return false;
}

Goal::Co PathSubstitutionGoal::init()
{
    trace("init");

    worker.store.addTempRoot(storePath);

    /* If the path already exists we're done. */
    if (!repair && worker.store.isValidPath(storePath)) {
        co_return doneSuccess(BuildResult::Success{.status = BuildResult::Success::AlreadyValid});
    }

    if (worker.store.config.getReadOnly())
        throw Error(
            "cannot substitute path '%s' - no write access to the Nix store", worker.store.printStorePath(storePath));

    /* Git source paths (`/nix/git/<oid>`) have no `.narinfo`: their identity
       is their Git object ID. A store with a Git source provider (a Worldtree
       mount, a fetching materializer) records the object if the provider has
       it. A store that keeps the bytes itself may fetch them from a binary
       cache that serves `git/<oid>.nar`, verified by Git ID. */
    if (storePath.isGit()) {
        if (worker.store.provideGitSource(storePath, repair) || fetchGitSourceNar(worker, storePath, repair))
            co_return doneSuccess(BuildResult::Success{.status = BuildResult::Success::Substituted});
        /* A filtered tree may be reproducible from a recipe a binary cache
           publishes, and its base fetched as above. A wrong recipe is an
           error. */
        if (worker.store.hasGitSourceProvider() || worker.store.acceptsGitSourceNars())
            for (const auto & sub : worker.getSubstituters()) {
                std::optional<GitSourceRecipe> recipe;
                try {
                    recipe = sub->queryGitSourceRecipe(storePath);
                } catch (Error & e) {
                    logWarning(e.info());
                    continue;
                }
                if (!recipe)
                    continue;
                Activity act(
                    *logger,
                    lvlInfo,
                    actUnknown,
                    fmt("reproducing '%s' from its recipe in '%s'",
                        worker.store.printStorePath(storePath),
                        sub->config.getHumanReadableURI()));
                if (worker.store.acceptsGitSourceNars() && recipe->base) {
                    auto base = StorePath::fromGitObject(*recipe->base);
                    if (!worker.store.isValidPath(base) && !worker.store.provideGitSource(base))
                        fetchGitSourceNar(worker, base, NoRepair);
                }
                worker.store.addGitSourceCopy(storePath, recipe, repair);
                co_return doneSuccess(BuildResult::Success{.status = BuildResult::Success::Substituted});
            }
        auto path = worker.store.printStorePath(storePath);
        co_return doneFailure(
            ecFailed,
            BuildResult::Failure{{
                .status = BuildResult::Failure::NoSubstituters,
                .msg =
                    worker.store.acceptsGitSourceNars()
                        ? (worker.store.hasGitSourceProvider()
                               ? HintFmt(
                                     "Git source '%s' is not available: the Git source provider does not have that object, no substituter serves it, and none has a recipe for it",
                                     path)
                               : HintFmt(
                                     "Git source '%s' is not available: no substituter serves that object, and none has a recipe for it",
                                     path))
                    : worker.store.hasGitSourceProvider()
                        ? HintFmt(
                              "Git source '%s' is not available: the Git source provider does not have that object, and no substituter has a recipe for it",
                              path)
                        : HintFmt(
                              "Git source '%s' is not available: this store keeps no Git sources (it has no Git source provider, such as the daemon setting 'git-source-worldtree', and does not fetch them from substituters without the 'git-source-imports' experimental feature)",
                              path),
            }});
    }

    auto subs = worker.getSubstituters();

    bool substituterFailed = false;
    std::optional<Error> lastStoresException = std::nullopt;

    for (const auto & sub : subs) {
        trace("trying next substituter");
        if (lastStoresException.has_value()) {
            logError(lastStoresException->info());
            lastStoresException.reset();
        }

        cleanup();

        /* The path the substituter refers to the path as. This will be
         * different when the stores have different names. */
        std::optional<StorePath> subPath;

        /* Path info returned by the substituter's query info operation. */
        std::shared_ptr<const ValidPathInfo> info;

        if (ca) {
            subPath = sub->makeFixedOutputPathFromCA(
                std::string{storePath.name()}, ContentAddressWithReferences::withoutRefs(*ca));
            if (sub->storeDir == worker.store.storeDir)
                assert(subPath == storePath);
        } else if (sub->storeDir != worker.store.storeDir) {
            continue;
        }

        try {
            // FIXME: make async
            info = sub->queryPathInfo(subPath ? *subPath : storePath);
        } catch (InvalidPath & e) {
            continue;
        } catch (SubstituterDisabled & e) {
            continue;
        } catch (Error & e) {
            lastStoresException = std::make_optional(std::move(e));
            continue;
        }

        if (info->path != storePath) {
            if (info->isContentAddressed(*sub) && info->references.empty()) {
                auto info2 = std::make_shared<ValidPathInfo>(*info);
                info2->path = storePath;
                info = info2;
            } else {
                printError(
                    "asked '%s' for '%s' but got '%s'",
                    sub->config.getHumanReadableURI(),
                    worker.store.printStorePath(storePath),
                    sub->printStorePath(info->path));
                continue;
            }
        }

        /* Update the total expected download size. */
        auto narInfo = std::dynamic_pointer_cast<const NarInfo>(info);

        maintainExpectedNar = std::make_unique<MaintainCount<uint64_t>>(worker.expectedNarSize, info->narSize);

        maintainExpectedDownload =
            narInfo && narInfo->fileSize
                ? std::make_unique<MaintainCount<uint64_t>>(worker.expectedDownloadSize, narInfo->fileSize)
                : nullptr;

        worker.updateProgress();

        /* Bail out early if this substituter lacks a valid
           signature. LocalStore::addToStore() also checks for this, but
           only after we've downloaded the path. */
        if (!sub->config.isTrusted && worker.store.pathInfoIsUntrusted(*info)) {
            warn(
                "ignoring substitute for '%s' from '%s', as it's not signed by any of the keys in 'trusted-public-keys'",
                worker.store.printStorePath(storePath),
                sub->config.getHumanReadableURI());
            continue;
        }

        Goals waitees;

        /* To maintain the closure invariant, we first have to realise the
           paths referenced by this one. */
        for (auto & i : info->references)
            if (i != storePath) /* ignore self-references */
                waitees.insert(worker.makePathSubstitutionGoal(i, pathRequired));

        co_await await(std::move(waitees));

        // FIXME: consider returning boolean instead of passing in reference
        bool out = false; // is mutated by tryToRun
        co_await tryToRun(subPath ? *subPath : storePath, sub, info, out);
        substituterFailed = substituterFailed || out;
    }

    /* None left.  Terminate this goal and let someone else deal
       with it. */

    if (substituterFailed) {
        worker.failedSubstitutions++;
        worker.updateProgress();
    }
    if (lastStoresException.has_value()) {
        if (!worker.settings.tryFallback) {
            throw *lastStoresException;
        } else
            logError(lastStoresException->info());
    }

    /* Hack: don't indicate failure if there were no substituters.
       In that case the calling derivation should just do a
       build. */
    co_return doneFailure(
        substituterFailed || pathRequired ? ecFailed : ecNoSubstituters,
        BuildResult::Failure{{
            .status = BuildResult::Failure::NoSubstituters,
            .msg = HintFmt(
                "path '%s' is required, but there is no substituter that can build it",
                worker.store.printStorePath(storePath)),
        }});
}

Goal::Co PathSubstitutionGoal::tryToRun(
    StorePath subPath, nix::ref<Store> sub, std::shared_ptr<const ValidPathInfo> info, bool & substituterFailed)
{
    trace("all references realised");

    if (nrFailed > 0) {
        co_return doneFailure(
            nrNoSubstituters > 0 ? ecNoSubstituters : ecFailed,
            BuildResult::Failure{{
                .status = BuildResult::Failure::DependencyFailed,
                .msg = HintFmt(
                    "some references of path '%s' could not be realised", worker.store.printStorePath(storePath)),
            }});
    }

    for (auto & i : info->references)
        /* ignore self-references */
        if (i != storePath) {
            if (!worker.store.isValidPath(i)) {
                throw Error(
                    "reference '%s' of path '%s' is not a valid path",
                    worker.store.printStorePath(i),
                    worker.store.printStorePath(storePath));
            }
        }

    co_await yield();

    trace("trying to run");

    /* Make sure that we are allowed to start a substitution.  Note that even
       if maxSubstitutionJobs == 0, we still allow a substituter to run. This
       prevents infinite waiting. */
    while (worker.getNrSubstitutions() >= std::max(1U, (unsigned int) worker.settings.maxSubstitutionJobs)) {
        co_await waitForBuildSlot();
    }

    auto maintainRunningSubstitutions = std::make_unique<MaintainCount<uint64_t>>(worker.runningSubstitutions);
    worker.updateProgress();

#ifndef _WIN32
    outPipe.create();
#else
    outPipe.createAsyncPipe(worker.ioport.get());
#endif

    auto promise = std::promise<std::shared_ptr<const ValidPathInfo>>();

    thr = std::thread([this, &promise, &subPath, &sub]() {
        try {
            ReceiveInterrupts receiveInterrupts;

            /* Wake up the worker loop when we're done. */
            Finally updateStats([this]() { outPipe.writeSide.close(); });

            Activity act(
                *logger,
                actSubstitute,
                Logger::Fields{worker.store.printStorePath(storePath), sub->config.getHumanReadableURI()});
            PushActivity pact(act.id);

            promise.set_value(
                copyStorePath(*sub, worker.store, subPath, repair, sub->config.isTrusted ? NoCheckSigs : CheckSigs));
        } catch (...) {
            promise.set_exception(std::current_exception());
        }
    });

    worker.childStarted(
        shared_from_this(),
        {
#ifndef _WIN32
            outPipe.readSide.get()
#else
            &outPipe
#endif
        },
        true,
        false);

    while (true) {
        auto event = co_await WaitForChildEvent{};
        if (std::get_if<ChildOutput>(&event)) {
            // Substitution doesn't process child output
        } else if (std::get_if<ChildEOF>(&event)) {
            break;
        } else if (std::get_if<TimedOut>(&event)) {
            unreachable(); // Substitution doesn't use timeouts
        }
    }

    trace("substitute finished");

    thr.join();
    worker.childTerminated(this);

    std::shared_ptr<const Provenance> provenance;

    try {
        auto info = promise.get_future().get();
        if (info)
            provenance = info->provenance;
    } catch (std::exception & e) {
        /* Cause the parent build to fail unless --fallback is given,
           or the substitute has disappeared. The latter case behaves
           the same as the substitute never having existed in the
           first place. */
        try {
            throw;
        } catch (SubstituteGone & sg) {
            /* Missing NARs are expected when they've been garbage collected.
               This is not a failure, so log as a warning instead of an error. */
            logWarning({.msg = sg.info().msg});
        } catch (...) {
            printError(e.what());
            substituterFailed = true;
        }

        co_return Return{};
    }

    worker.markContentsGood(storePath);

    printMsg(lvlChatty, "substitution of path '%s' succeeded", worker.store.printStorePath(storePath));

    maintainRunningSubstitutions.reset();

    maintainExpectedSubstitutions.reset();
    worker.doneSubstitutions++;

    if (maintainExpectedDownload) {
        auto fileSize = maintainExpectedDownload->delta;
        maintainExpectedDownload.reset();
        worker.doneDownloadSize += fileSize;
    }

    assert(maintainExpectedNar);
    worker.doneNarSize += maintainExpectedNar->delta;
    maintainExpectedNar.reset();

    worker.updateProgress();

    auto success = BuildResult::Success{.status = BuildResult::Success::Substituted, .provenance = provenance};

    logger->result(
        getCurActivity(), resBuildResult, nlohmann::json(KeyedBuildResult({success}, DerivedPath::Opaque{storePath})));

    co_return doneSuccess(std::move(success));
}

void PathSubstitutionGoal::cleanup()
{
    try {
        if (thr.joinable()) {
            // FIXME: signal worker thread to quit.
            thr.join();
            worker.childTerminated(this, JobCategory::Substitution);
        }

        outPipe.close();
    } catch (...) {
        ignoreExceptionInDestructor();
    }
}

} // namespace nix
