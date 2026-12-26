#include "described_extension_installation.hpp"
#include "web_engine.hpp"

#include <algorithm>
#include <fstream>
#include <random>
#include <set>
#include <stdexcept>

namespace safarium {
namespace {
namespace fs = std::filesystem;
std::set<std::string> changing;
constexpr auto changedError = "This extension changed in another window. Open Edit Extension again.";
constexpr auto busyError = "An update for this extension is already in progress.";

std::string pathText(const fs::path& path) {
    auto text = path.u8string();
    return {text.begin(), text.end()};
}
fs::path packageRoot() {
    auto root = BrowserSettingsStore::appSupportDir();
    return fs::path(std::u8string(root.begin(), root.end())) / "Profile/SafariumExtensions";
}
fs::path storedPath(const std::string& value) { return fs::path(std::u8string(value.begin(), value.end())); }

bool isManaged(const fs::path& path, const fs::path& root) {
    std::error_code ec;
    auto actual = fs::weakly_canonical(path, ec);
    if (ec) return false;
    auto canonicalRoot = fs::weakly_canonical(root, ec);
    if (ec) return false;
    auto relative = actual.lexically_relative(canonicalRoot);
    return !relative.empty() && relative != "." && *relative.begin() != ".." && !relative.is_absolute();
}

const InstalledExtension* installed(const ExtensionRegistryStore& registry, const std::string& id) {
    auto& extensions = registry.extensions();
    auto entry = std::find_if(extensions.begin(), extensions.end(), [&](const auto& ext) { return ext.id == id; });
    return entry == extensions.end() ? nullptr : &*entry;
}

struct Operation {
    std::string draftID, replacingID;
    fs::path directory, backup, stage;
    bool reserved = false, swapped = false, backedUp = false, committed = false, priorEnabled = false;
    std::shared_ptr<ExtensionRegistryStore> registry;
    DescribedExtensionInstallation::Completion completion;
    bool restore() {
        if (!swapped || committed) return true;
        std::error_code ec;
        fs::remove_all(directory, ec);
        if (ec) return false;
        if (backedUp) {
            fs::rename(backup, directory, ec);
            if (ec) return false; // retain the backup for recovery
        }
        swapped = false;
        return true;
    }
    void cleanup() {
        std::error_code ec;
        if (!swapped || committed) if (!stage.empty()) fs::remove_all(stage, ec);
        if (reserved) { changing.erase(draftID); reserved = false; }
    }
    ~Operation() { if (reserved) { restore(); cleanup(); } }
    void finish(bool ok, std::string result) {
        cleanup();
        auto done = std::move(completion);
        if (done) done(ok, std::move(result));
    }
};

std::shared_ptr<Operation> begin(const DescribedExtensionDraft& draft, std::shared_ptr<ExtensionRegistryStore> registry,
                                 DescribedExtensionInstallation::Completion done) {
    if (!registry || !draft.validate()) { if (done) done(false, "The extension has invalid permissions or has reached its update limit."); return {}; }
    if (!changing.insert(draft.id).second) { if (done) done(false, busyError); return {}; }
    auto op = std::make_shared<Operation>();
    op->draftID = draft.id; op->reserved = true; op->registry = std::move(registry); op->completion = std::move(done);
    return op;
}
} // namespace

std::optional<DescribedExtensionDraft> DescribedExtensionInstallation::read(const fs::path& directory) {
    std::ifstream stream(directory / DescribedExtensionDraft::metadataFilename, std::ios::binary | std::ios::ate);
    const auto size = stream.tellg();
    if (!stream || size <= 0 || size > static_cast<std::streamoff>(DescribedExtensionDraft::maxMetadataBytes)) return {};
    std::string text(static_cast<size_t>(size), '\0');
    if (!stream.seekg(0).read(text.data(), size)) return {};
    return DescribedExtensionDraft::parse(text);
}

bool DescribedExtensionInstallation::write(const DescribedExtensionDraft& draft, const fs::path& directory, std::string* error) {
    auto files = draft.packageFiles(error);
    if (!files) return false;
    std::error_code ec;
    if (fs::exists(directory, ec) || !fs::create_directories(directory, ec)) {
        if (error) *error = "Safarium could not create the extension package.";
        return false;
    }
    for (const auto& [name, data] : *files) {
        auto path = directory / fs::path(std::u8string(name.begin(), name.end()));
        fs::create_directories(path.parent_path(), ec);
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file.write(data.data(), static_cast<std::streamsize>(data.size()));
        file.close();
        if (ec || !file) {
            fs::remove_all(directory, ec);
            if (error) *error = "Safarium could not write the extension package.";
            return false;
        }
    }
    return true;
}

void DescribedExtensionInstallation::install(DescribedExtensionDraft draft, std::optional<std::string> replacingID,
    std::shared_ptr<ExtensionRegistryStore> registry, Completion completion) {
    auto op = begin(draft, std::move(registry), std::move(completion));
    if (!op) return;
    try {
        auto root = fs::weakly_canonical(packageRoot());
        fs::create_directories(root);
        op->directory = root / ("unpacked-described-" + draft.id);
        if (replacingID) {
            auto entry = installed(*op->registry, *replacingID);
            auto current = entry ? read(storedPath(entry->path)) : std::nullopt;
            if (!entry || !current || current->id != draft.id || current->revision != draft.revision ||
                !isManaged(storedPath(entry->path), root)) { op->finish(false, changedError); return; }
            if (current->revision >= 65535) { op->finish(false, "The extension has reached its update limit."); return; }
            op->directory = storedPath(entry->path);
            op->replacingID = *replacingID;
            op->priorEnabled = entry->enabled;
            draft.revision = current->revision + 1;
        } else if (fs::exists(op->directory)) { op->finish(false, changedError); return; }
        auto stage = root / (".described-" + draft.id + "-" + std::to_string(std::random_device{}()));
        if (!fs::create_directory(stage)) { op->finish(false, "Safarium could not create the extension package."); return; }
        op->stage = stage;
        auto prepared = stage / "package";
        std::string error;
        if (!write(draft, prepared, &error)) { op->finish(false, error); return; }
        op->backup = stage / "previous";
        if (fs::exists(op->directory)) { fs::rename(op->directory, op->backup); op->backedUp = true; }
        op->swapped = op->backedUp;
        fs::rename(prepared, op->directory);
        op->swapped = true;
    } catch (const std::exception&) {
        const bool restored = op->restore();
        op->finish(false, restored ? "Safarium could not prepare this extension package." : "Safarium could not restore the previous extension package.");
        return;
    }
    auto path = pathText(op->directory);
    WebEngine::shared().loadUnpackedExtension(path, [op, path](bool ok, std::string id) {
        if (ok && (op->replacingID.empty() || op->replacingID == id) && op->registry->registerInstalled(id, path)) {
            op->committed = true;
            op->finish(true, id);
            return;
        }
        auto rollback = [op](bool disabled, std::string) {
            if (!disabled || !op->restore()) { op->finish(false, "Chromium could not restore the extension."); return; }
            if (op->replacingID.empty()) { op->finish(false, "Chromium could not install this extension."); return; }
            WebEngine::shared().loadUnpackedExtension(pathText(op->directory), [op](bool restored, std::string) {
                if (restored && !op->priorEnabled) {
                    WebEngine::shared().setExtensionEnabled(op->replacingID, false, [op](bool disabled, std::string) {
                        op->finish(false, disabled ? "Chromium could not install the update; the previous revision was restored."
                                                   : "Chromium could not restore the previous extension state.");
                    });
                } else op->finish(false, restored ? "Chromium could not install the update; the previous revision was restored."
                                                   : "Chromium could not restore the previous extension revision.");
            });
        };
        if (ok) WebEngine::shared().setExtensionEnabled(id, false, std::move(rollback));
        else rollback(true, {});
    });
}

void DescribedExtensionInstallation::remove(const DescribedExtensionDraft& draft, const std::string& id,
    std::shared_ptr<ExtensionRegistryStore> registry, Completion completion) {
    auto op = begin(draft, std::move(registry), std::move(completion));
    if (!op) return;
    const auto entry = installed(*op->registry, id);
    auto current = entry ? read(storedPath(entry->path)) : std::nullopt;
    if (!entry || !current || current->id != draft.id || current->revision != draft.revision ||
        !isManaged(storedPath(entry->path), packageRoot())) { op->finish(false, changedError); return; }
    op->directory = storedPath(entry->path);
    const bool wasEnabled = entry->enabled;
    // The source's RemoveDescribed operation disables (tolerating already-unloaded items) before removing managed files.
    WebEngine::shared().removeDescribedExtension(id, [op, id, wasEnabled](bool ok, std::string) {
        if (!ok) { op->finish(false, "Chromium could not delete this extension. Try again."); return; }
        if (!op->registry->removeInstalled(id)) {
            if (wasEnabled) WebEngine::shared().setExtensionEnabled(id, true, [op](bool, std::string) {
                op->finish(false, "Safarium could not update the extension registry.");
            });
            else op->finish(false, "Safarium could not update the extension registry.");
            return;
        }
        std::error_code ec;
        fs::remove_all(op->directory, ec);
        op->finish(!ec, ec ? "Safarium could not remove the extension package." : id);
    });
}
} // namespace safarium
