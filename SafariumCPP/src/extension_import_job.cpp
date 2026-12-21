#include "extension_import_job.hpp"
#include "browser_settings.hpp"
#include "web_engine.hpp"

#include <algorithm>
#include <chrono>
#include <random>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>

#ifdef __APPLE__
#include <cstdlib>
extern "C" char* SafariumConvertWebExtension(const char*, const char*, const char*, bool);
#endif

namespace safarium {
namespace fs = std::filesystem;
namespace {
std::string utf8Path(const fs::path& path) {
    auto bytes = path.u8string();
    return std::string(bytes.begin(), bytes.end());
}

bool validID(const std::string& id) {
    return id.size() == 32 && std::all_of(id.begin(), id.end(), [](char ch) { return ch >= 'a' && ch <= 'p'; });
}

bool within(const fs::path& path, const fs::path& root) {
    auto rel = path.lexically_relative(root);
    return !rel.empty() && *rel.begin() != ".." && !rel.is_absolute();
}
std::mutex reservationsMutex;
std::set<fs::path> reservations;
} // namespace

struct ExtensionImportJob::Package {
    fs::path temporary, path, backup;
    bool active = false, backedUp = false, installed = false;
    bool reserved = false;
    ~Package() {
        struct Release { Package& package; ~Release() {
            if (!package.reserved) return;
            std::lock_guard lock(reservationsMutex);
            reservations.erase(package.path);
        } } release{*this};
        std::error_code ec;
        if (active && !installed) {
            fs::remove_all(path, ec);
            if (backedUp) {
                ec.clear();
                fs::rename(backup, path, ec);
                if (ec) return; // preserve the backup if restoration failed
            }
        }
        if (!temporary.empty()) fs::remove_all(temporary, ec);
    }
};

ExtensionImportJob::ExtensionImportJob(std::vector<ImportedExtensionCandidate> candidates,
    std::shared_ptr<ExtensionRegistryStore> registry, std::function<void()> changed)
    : candidates_(std::move(candidates)), registry_(std::move(registry)), changed_(std::move(changed)) {
    const auto base = BrowserSettingsStore::appSupportDir();
    root_ = fs::path(std::u8string(base.begin(), base.end())) / "Profile/SafariumExtensions";
}

bool ExtensionImportJob::finished() const { return next_ >= candidates_.size() && !awaiting_ && !preparation_.valid(); }
float ExtensionImportJob::progress() const {
    if (candidates_.empty()) return 1.f;
    return float(next_) / float(candidates_.size());
}

std::shared_ptr<ExtensionImportJob::Package> ExtensionImportJob::prepare(const ImportedExtensionCandidate& candidate,
                                                                        const fs::path& root) {
    if (!validID(candidate.id)) throw std::runtime_error("Invalid extension ID.");
    auto compatibility = ExtensionCompatibilityConverter::analyze(candidate.localDirectory, candidate.fromSafariBundle);
    if (!compatibility.isImportable()) throw std::runtime_error(compatibility.detailTooltip());
    auto package = std::make_shared<Package>();
    fs::create_directories(root);
    const auto temporary = root / (".import-" + std::to_string(std::random_device{}()) + "-" + std::to_string(std::random_device{}()));
    if (!fs::create_directory(temporary)) throw std::runtime_error("Could not stage extension.");
    package->temporary = temporary;
    const auto canonicalRoot = fs::weakly_canonical(root);
    if (candidate.packagePrefix != "unpacked-" && candidate.packagePrefix != "crx-")
        throw std::runtime_error("Invalid extension package type.");
    package->path = canonicalRoot / (candidate.packagePrefix + candidate.id);
    if (!candidate.replaceDirectory.empty()) {
        auto replacement = fs::weakly_canonical(candidate.replaceDirectory);
        if (!within(replacement,canonicalRoot) || replacement.parent_path()!=canonicalRoot)
            throw std::runtime_error("Existing extension package is outside managed storage.");
        package->path = replacement;
    }
    {
        std::lock_guard lock(reservationsMutex);
        package->reserved = reservations.insert(package->path).second;
        if (!package->reserved) throw std::runtime_error("This extension is already being imported.");
    }
    package->backup = temporary / "previous";
    auto staged = temporary / "package";
    auto source = fs::canonical(candidate.localDirectory);
    if (within(fs::weakly_canonical(root), source)) throw std::runtime_error("Extension source overlaps staging.");
    if (compatibility.kind == ExtensionCompatibility::Kind::Convertible) {
#ifdef __APPLE__
        const auto conversionRoot = temporary / "converted";
        std::unique_ptr<char, decltype(&std::free)> error(
            SafariumConvertWebExtension(source.c_str(), candidate.id.c_str(), conversionRoot.c_str(), candidate.fromSafariBundle),
            &std::free);
        if (error) throw std::runtime_error(error.get());
        auto converted = conversionRoot / candidate.id;
#else
        auto converted = ExtensionCompatibilityConverter::convertToChromiumMV3(source, candidate.id, temporary / "converted");
#endif
        fs::rename(converted, staged);
    } else fs::copy(source, staged, fs::copy_options::recursive | fs::copy_options::copy_symlinks);
    // An imported extension must not carry links that expose files outside its own package.
    for (const auto& entry : fs::recursive_directory_iterator(staged)) {
        if (!entry.is_symlink()) continue;
        std::error_code ec;
        auto target = fs::weakly_canonical(entry.path(), ec);
        if (ec || !within(target, fs::canonical(staged))) throw std::runtime_error("Extension contains an external file link.");
    }
    if (fs::exists(fs::symlink_status(package->path))) {
        fs::rename(package->path, package->backup);
        package->backedUp = true;
    }
    package->active = true;
    fs::rename(staged, package->path);
    return package;
}

void ExtensionImportJob::completed(bool success) {
    const auto& name = candidates_[next_].name;
    status_ = success ? "Installed " + name : "Could not install " + name;
    if (!success) failed_.push_back(candidates_[next_]);
    ++next_;
    awaiting_ = false;
}

void ExtensionImportJob::advance() {
    if (finished() || awaiting_) return;
    if (preparation_.valid()) {
        if (preparation_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        std::shared_ptr<Package> package;
        try { package = preparation_.get(); }
        catch (const std::exception& error) {
            const bool manual = candidates_[next_].manualInstall;
            completed(false);
            if (manual) status_ += std::string(". ") + error.what();
            return;
        }
        awaiting_ = true;
        auto self = shared_from_this();
        auto path = utf8Path(package->path);
        WebEngine::shared().loadUnpackedExtension(path, [self, package, path](bool ok, std::string id) {
            if (!ok) { self->completed(false); return; }
            if (self->registry_->registerInstalled(id, path, self->candidates_[self->next_].storeID)) {
                package->installed = true;
                if (self->changed_) self->changed_();
                self->completed(true);
                return;
            }
            // Registry persistence failed. Disable the accepted extension before
            // trying removal, since Chromium may require another user gesture.
            WebEngine::shared().setExtensionEnabled(id, false, [self, package, id](bool disabled, std::string) {
                if (!disabled) { package->installed = true; self->completed(false); return; }
                WebEngine::shared().uninstallExtension(id, [self, package](bool, std::string) {
                    self->completed(false);
                });
            });
        });
        return;
    }
    const auto& candidate = candidates_[next_];
    if (!candidate.manualInstall && std::any_of(registry_->extensions().begin(), registry_->extensions().end(), [&](const auto& entry) {
        return entry.id == candidate.id || entry.name == candidate.name;
    })) { ++next_; status_ = "Skipped " + candidate.name; return; }
    status_ = (candidate.compatibility.kind == ExtensionCompatibility::Kind::Convertible ? "Converting & installing " : "Installing ") +
              candidate.name + "… (" + std::to_string(next_ + 1) + "/" + std::to_string(candidates_.size()) + ")";
    std::packaged_task<std::shared_ptr<Package>()> task([candidate, root = root_] { return prepare(candidate, root); });
    preparation_ = task.get_future();
    std::thread(std::move(task)).detach();
}
} // namespace safarium
