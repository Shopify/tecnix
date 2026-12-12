#include "nix/store/daemon.hh"
#include "nix/store/globals.hh"
#include "nix/store/filetransfer.hh"
#include "nix/store/git-source-materializer.hh"
#include "nix/util/logging.hh"
#include "nix/util/strings.hh"

namespace nix::daemon {

void applyClientSettingsOverrides(const StringMap & overrides, TrustedFlag trusted)
{
    for (auto & i : overrides) {
        auto & name(i.first);
        auto & value(i.second);

        auto setSubstituters = [&](Setting<std::vector<StoreReference>> & res) {
            if (name != res.name && res.aliases.count(name) == 0)
                return false;
            std::set<StoreReference> trusted = settings.trustedSubstituters;
            for (auto & ref : settings.getWorkerSettings().substituters.get())
                trusted.insert(ref);
            std::vector<StoreReference> subs;
            auto ss = tokenizeString<Strings>(value);
            for (auto & s : ss) {
                auto ref = StoreReference::parse(s);
                auto tryTrust = [&] {
                    if (trusted.count(ref))
                        return true;
                    if (auto * specified = std::get_if<StoreReference::Specified>(&ref.variant);
                        specified && !hasSuffix(specified->authority, "/")) {
                        specified->authority += "/";
                        if (trusted.count(ref))
                            return true;
                    }
                    return false;
                };
                if (tryTrust())
                    subs.push_back(std::move(ref));
                else
                    warn(
                        "ignoring untrusted substituter '%s', you are not a trusted user.\n"
                        "Run `man nix.conf` for more information on the `substituters` configuration option.",
                        s);
            }
            res = std::move(subs);
            return true;
        };

        try {
            if (gitSourceMaterializerSettings.isDaemonOnlySetting(name)) {
                warn("ignoring client-specified daemon-only setting '%s'", name);
            } else if (name == "ssh-auth-sock") // obsolete
                ;
            else if (name == experimentalFeatureSettings.experimentalFeatures.name) {
                // We don’t want to forward the experimental features to
                // the daemon, as that could cause some pretty weird stuff
                if (parseFeatures(tokenizeString<StringSet>(value))
                    != experimentalFeatureSettings.experimentalFeatures.get())
                    debug("Ignoring the client-specified experimental features");
            } else if (name == "plugin-files") {
                warn(
                    "Ignoring the client-specified plugin-files.\n"
                    "The client specifying plugins to the daemon never made sense, and was removed in Nix >=2.14.");
            } else if (
                trusted || name == settings.getWorkerSettings().buildTimeout.name
                || name == settings.getWorkerSettings().maxSilentTime.name
                || name == settings.getWorkerSettings().pollInterval.name || name == "connect-timeout"
                || name == loggerSettings.sessionId.name || (name == "builders" && value == "")) {
                settings.set(name, value);
                fileTransferSettings.set(name, value);
            } else if (setSubstituters(settings.getWorkerSettings().substituters))
                ;
            else
                warn(
                    "ignoring the client-specified setting '%s', because it is a restricted setting and you are not a trusted user",
                    name);
        } catch (UsageError & e) {
            logWarning(e.info());
        }
    }
}

} // namespace nix::daemon
