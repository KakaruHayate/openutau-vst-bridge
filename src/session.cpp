#include "session.h"

#include "clock.h"
#include "log.h"
#include "messages.h"

#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>
#include <utility>

namespace bridge {

Session::~Session() {
    Stop();
}

bool Session::Start() {
    if (running_.load()) {
        return true;
    }
    if (!listener_.Start()) {
        return false;
    }
    // Bound first, advertised second: OpenUtau reads an advertisement as a promise that the port
    // is already listening, and deletes any file whose port it can bind itself (§4). The display
    // name is left to the stem, since a host does not say which track a plugin is on until later.
    if (!discovery_.Publish(listener_.Port(), std::string())) {
        listener_.Stop();
        return false;
    }
    stop_.store(false);
    running_.store(true);
    worker_ = std::thread([this] { Run(); });
    BRIDGE_INFO("Bridge listening on port %d.", listener_.Port());
    return true;
}

void Session::Stop() {
    if (!running_.load()) {
        return;
    }
    stop_.store(true);
    if (worker_.joinable()) {
        worker_.join();
    }
    // After the worker is gone: an advertisement must never outlive the thread that would
    // answer on it.
    discovery_.Remove();
    listener_.Stop();
    connection_.reset();
    stream_.reset();
    connected_.store(false);
    running_.store(false);
}

void Session::Run() {
    while (!stop_.load()) {
        PumpInputs();
        ServeConnection();
        PumpBinding();
        PumpPlayhead();
        PumpTempo();
        if (dirty_) {
            dirty_ = false;
            Republish();
        }
        // Stored after the snapshot it describes, so a bounce that sees "synced" is looking at a
        // timeline that already holds every part rather than one about to be replaced.
        synced_.store(store_.Missing(layout_).empty());
        // Retired snapshots are freed here, on this thread: releasing one can take a lock inside
        // the allocator, and the audio thread is the one thread that must never wait for it.
        timeline_.Collect();
    }
}

void Session::PumpInputs() {
    double rate = hostRate_.load();
    if (rate > 0.0 && rate != store_.HostSampleRate()) {
        BRIDGE_INFO("Host sample rate is %.0f Hz; every part is converted again at it.", rate);
        store_.SetHostSampleRate(rate);
        dirty_ = true;
        if (connection_ != nullptr) {
            // The layout still names the parts and §6.2 has no message for asking OpenUtau to
            // re-send one, so the hashes are the whole request.
            connection_->RequestAudio(store_.Missing(layout_));
        } else if (!layout_.empty()) {
            BRIDGE_WARN("Nothing is connected to re-pull %zu parts from; they are silent until "
                        "OpenUtau comes back.",
                        layout_.size());
        }
    }
    bool rebind = false;
    // A restore is what the host already holds, so only a change from it counts as one.
    std::string previousId = binding_.trackId;
    {
        std::lock_guard<std::mutex> lock(bindingMutex_);
        if (restorePending_) {
            restorePending_ = false;
            binding_ = restored_;
            previousId = restored_.trackId;
            rebind = true;
        }
        hostTrackName_ = hostTrackNameIn_;
    }
    int pick = pick_.exchange(-1);
    if (pick >= 0) {
        // A pick names a position; the id is whatever track is there, adopted by Resolve.
        binding_.trackId.clear();
        binding_.trackNo = pick;
        rebind = true;
    }
    if (rebind) {
        Rebind(previousId);
    }
    // A start nobody is connected to hear is not owed a notification, so the flag is consumed
    // either way rather than held for a connection that may never arrive.
    if (playbackStarted_.exchange(false) && connection_ != nullptr) {
        connection_->SendNotification(kind::kPlaybackStarted, BuildEmptyPayload());
    }
}

void Session::ServeConnection() {
    if (connection_ != nullptr) {
        if (connection_->Poll(kPollMs)) {
            return;
        }
        BRIDGE_INFO("Connection ended: %s", connection_->EndDetail().c_str());
        connection_.reset();
        stream_.reset();
        connected_.store(false);
        // The snapshot and the audio behind it are kept: a project whose editor has closed is
        // still a project the DAW can play and mix.
        return;
    }
    std::unique_ptr<SocketStream> accepted = listener_.Accept(kPollMs);
    if (!accepted) {
        return;
    }
    BRIDGE_INFO("OpenUtau connected on port %d.", listener_.Port());
    stream_ = std::move(accepted);
    // Cast here rather than in make_unique: the handler base is private, so only a member of
    // this class may perform the conversion.
    connection_ = std::make_unique<Connection>(stream_.get(),
                                               static_cast<ConnectionHandler *>(this));
    connected_.store(true);
    bindingSent_ = false;  // Every OpenUtau that connects hears the binding after its init.
    // A fresh connection knows nothing of what was reported before it. Inverting the last-sent
    // play state makes the current one a change, so position and tempo are reported immediately
    // rather than after their first interval.
    sentPlaying_ = !playing_.load();
    sentPositionMs_ = 0.0;
    lastPlayheadMs_ = 0;
    // A fresh connection re-learns the base tempo rather than assuming the last one still holds;
    // the anchor rule in PumpTempo decides when there is anything to learn it from.
    tempoSent_ = false;
    tempoPending_ = false;
    lastTempoSentMs_ = 0;
}

void Session::Republish() {
    // The store's rate rather than the host's: it is the rate the clips have actually been
    // converted to, so a snapshot can never claim one its audio is not at.
    timeline_.Publish(BuildTimeline(layout_, tracks_, store_, route_, store_.HostSampleRate(),
                                    binding_.trackId));
}

void Session::Rebind(std::string previousId) {
    const int previousTrackNo = trackNo_.load();
    const bool wasUnbound = unbound_.load();
    // A peer without ids cannot preserve or validate a 1.3 binding. Position is the whole
    // binding there, so drop the remembered id rather than carrying a stale one back to a
    // later 1.3 session, where it could name nothing and silence the instance. A 1.3 list
    // will adopt an id again at this position.
    if (tracksReceived_ && !tracks_.empty() && !TracksCarryIds(tracks_) &&
        !binding_.trackId.empty()) {
        binding_.trackId.clear();
    }
    Resolution resolved = Resolve(&binding_, tracks_);
    route_ = resolved.trackNo;
    // A pick the worker has not taken yet already set the value the host and window show; it
    // is not overwritten with the position it replaces. The next round binds it. The store only
    // happens if the value is still the one read above, so a pick that lands in between wins.
    if (pick_.load() < 0) {
        int expected = previousTrackNo;
        trackNo_.compare_exchange_strong(expected, binding_.trackNo);
    }
    // Unbound means bound to an id the project lacks; a position past the end with no id is
    // just an instance with nothing to play yet, and so is one that has seen no track list.
    unbound_.store(resolved.trackNo < 0 && !binding_.trackId.empty() && tracksReceived_ &&
                   (tracks_.empty() || TracksCarryIds(tracks_)));
    {
        std::lock_guard<std::mutex> lock(bindingMutex_);
        savedBinding_ = binding_;
    }
    bool notify = false;
    if (binding_.trackId != previousId) {
        stateDirty_.store(true);
        notify = true;
    }
    // The parameter's text follows the binding too: an unbound instance shows no track name.
    if (binding_.trackNo != previousTrackNo || unbound_.load() != wasUnbound) {
        paramsChanged_.store(true);
        valueMoved_.store(true);
        notify = true;
    }
    if (notify && notifyHost_) {
        notifyHost_();
    }
    if (resolved.adopted) {
        BRIDGE_INFO("Bound to track %s, at position %d.", binding_.trackId.c_str(),
                    binding_.trackNo + 1);
    } else if (resolved.trackNo < 0 && !binding_.trackId.empty()) {
        BRIDGE_INFO("Track %s is not in the project; silent until it is.",
                    binding_.trackId.c_str());
    }
    dirty_ = true;
}

void Session::PumpBinding() {
    if (connection_ == nullptr || !connection_->IsInitialized()) {
        return;
    }
    if (bindingSent_ && binding_.trackId == sentTrackId_ &&
        hostTrackName_ == sentHostTrackName_) {
        return;
    }
    if (connection_->SendNotification(kind::kBindingChanged,
                                      BuildBindingChangedPayload(binding_.trackId,
                                                                 hostTrackName_))) {
        bindingSent_ = true;
        sentTrackId_ = binding_.trackId;
        sentHostTrackName_ = hostTrackName_;
    }
}

bool Session::OnBindTrack(const std::string &trackId, std::string *error) {
    // Accept an id the last updateTracks did not name: that list is debounced, so a track the
    // user has just added or reordered can be newer than it. The binding is then missing until
    // the next updateTracks, exactly as for a track deleted after it was bound.
    //
    // The confirmation is not a change, so Rebind would have nothing to send. The host waits
    // for bindingChanged after every successful bindTrack, even when it names the current id;
    // reset the sent mark so the next PumpBinding reports it.
    (void)error;
    const std::string previousId = binding_.trackId;
    binding_.trackId = trackId;
    bindingSent_ = false;
    Rebind(previousId);
    return true;
}

void Session::RestoreBinding(const Binding &binding) {
    Binding clamped = binding;
    clamped.trackNo = std::clamp(binding.trackNo, 0, kMaxTrackNo);
    pick_.store(-1);
    trackNo_.store(clamped.trackNo);
    std::lock_guard<std::mutex> lock(bindingMutex_);
    restored_ = clamped;
    restorePending_ = true;
}

Binding Session::SavedBinding() const {
    std::lock_guard<std::mutex> lock(bindingMutex_);
    Binding binding = restorePending_ ? restored_ : savedBinding_;
    int pick = pick_.load();
    if (pick >= 0) {
        binding.trackId.clear();
        binding.trackNo = pick;
    }
    return binding;
}

void Session::SetHostTrackName(const std::string &name) {
    std::lock_guard<std::mutex> lock(bindingMutex_);
    hostTrackNameIn_ = name;
}

std::string Session::TrackNameAt(int trackNo) const {
    if (unbound_.load() && trackNo == trackNo_.load()) {
        return std::string();  // That position now holds another track, not this instance's.
    }
    std::lock_guard<std::mutex> lock(uiMutex_);
    if (trackNo < 0 || static_cast<size_t>(trackNo) >= uiTracks_.size()) {
        return std::string();
    }
    return uiTracks_[static_cast<size_t>(trackNo)].name;
}

void Session::OnUstx(const std::string &ustx) {
    ustx_ = ustx;
    BRIDGE_INFO("Project baseline received, %zu bytes.", ustx.size());
}

std::vector<std::string> Session::OnPartLayout(const std::vector<PartLayout> &parts) {
    layout_ = parts;
    std::vector<std::string> missing = store_.Missing(parts);
    std::vector<std::string> named;
    named.reserve(parts.size());
    for (const PartLayout &part : parts) {
        if (!part.audioHash.empty()) {
            named.push_back(part.audioHash);
        }
    }
    // A layout is the whole truth about the project, so what it does not name is a part that was
    // deleted or re-rendered — and part audio is by far the largest thing this plugin holds.
    store_.Retain(named);
    dirty_ = true;
    return missing;
}

void Session::OnTracks(const std::vector<TrackInfo> &tracks) {
    // The parameter's text carries the track names, so a rename is a text change for the host.
    bool namesChanged = tracks.size() != tracks_.size() ||
                        !std::equal(tracks.begin(), tracks.end(), tracks_.begin(),
                                    [](const TrackInfo &a, const TrackInfo &b) {
                                        return a.name == b.name;
                                    });
    // Worker-owned copy for the timeline; a second copy under the UI mutex for the window.
    tracks_ = tracks;
    tracksReceived_ = true;
    {
        std::lock_guard<std::mutex> lock(uiMutex_);
        uiTracks_ = tracks;
    }
    // A reorder moves the bound track, a deletion unbinds it, and the first list with ids is
    // what a binding saved before v1.3 adopts its id from. The host hears about new names only
    // after that, so a rescan never reads a text from before the binding was resolved.
    Rebind(binding_.trackId);
    if (namesChanged) {
        paramsChanged_.store(true);
        if (notifyHost_) {
            notifyHost_();
        }
    }
}

void Session::OnProjectInfo(const ProjectInfo &info) {
    {
        std::lock_guard<std::mutex> lock(uiMutex_);
        projectName_ = info.name;
        projectSaved_ = info.saved;
    }
    BRIDGE_INFO("Project is \"%s\" (%s).", info.name.c_str(),
                info.saved ? "saved" : "unsaved");
}

void Session::PumpPlayhead() {
    // A pending playbackStarted goes out first (PumpInputs sends it). Reporting a position
    // ahead of the start it belongs to would scramble the order at the receiver, so this
    // waits a round rather than racing the flag.
    if (playbackStarted_.load()) {
        return;
    }
    if (connection_ == nullptr || !hasPosition_.load()) {
        return;
    }
    bool playing = playing_.load();
    double positionMs = positionSeconds_.load() * 1000.0;
    int64_t now = NowMs();
    bool due = false;
    if (playing != sentPlaying_) {
        // A state change is never throttled: it is what tells OpenUtau the DAW has started,
        // stopped or begun scrubbing.
        due = true;
    } else if (playing) {
        due = now - lastPlayheadMs_ >= kPlayheadIntervalMs;
    } else {
        // Parked: only movement is news, so a scrub is reported and a still playhead is not.
        due = std::abs(positionMs - sentPositionMs_) > kPlayheadScrubMs;
    }
    if (!due) {
        return;
    }
    if (connection_->SendNotification(kind::kPlayhead,
                                      BuildPlayheadPayload(positionMs, playing))) {
        sentPlaying_ = playing;
        sentPositionMs_ = positionMs;
        lastPlayheadMs_ = now;
    }
}

void Session::PumpTempo() {
    if (connection_ == nullptr || !hasTempo_.load()) {
        return;
    }
    // What the receiver does with this value is compare it against its own project's tempo and
    // warn when the two disagree (PROTOCOL.md §6.2). That comparison only means anything at the
    // start of the host's timeline: there the host reports the project's *base* tempo, which is
    // what the other side is holding. Anywhere else it reports the tempo under the playhead,
    // which a project carrying a tempo map moves block by block — and a tempo map that matches
    // OpenUtau's aligns perfectly, because the audio was rendered through it before it arrived.
    // Reporting those samples would be a warning per ramp step about a mismatch that is not
    // there, so outside the anchor nothing is sent at all. Position and tempo are two atomics
    // from the same block, so the pair can straddle one block boundary; both halves are still at
    // the anchor, and a value that is merely a block old is absorbed by the settle wait below.
    if (!hasPosition_.load() || std::abs(positionSeconds_.load()) > kTempoAnchorSeconds) {
        tempoPending_ = false;
        return;
    }
    double tempo = tempo_.load();
    int64_t now = NowMs();
    if (tempo <= 0.0) {
        // A host that reports no usable tempo is not a source of one either: whatever was being
        // watched is gone, so when a real value comes back it starts its settle wait again rather
        // than inheriting the stillness of a number that was never a tempo.
        tempoPending_ = false;
        return;
    }
    // A value that is still moving is a drag of the tempo control or a host settling after a
    // seek: wait for it to hold still, so one edit becomes one notification rather than one per
    // poll. Any movement restarts the wait, including movement too small to be worth sending —
    // otherwise a slow drag would settle on a value it had already left.
    if (!tempoPending_ || std::abs(tempo - pendingTempo_) > kTempoJitter) {
        pendingTempo_ = tempo;
        pendingTempoSinceMs_ = now;
        tempoPending_ = true;
        return;
    }
    if (now - pendingTempoSinceMs_ < kTempoSettleMs) {
        return;
    }
    if (tempoSent_ && std::abs(tempo - sentTempo_) <= kTempoEpsilon) {
        return;  // Settled, and already the value the other side is holding.
    }
    if (tempoSent_ && now - lastTempoSentMs_ < kTempoMinIntervalMs) {
        return;  // Too soon after the last one: the receiver shows each of these as a dialog.
    }
    if (connection_->SendNotification(kind::kBpm, BuildBpmPayload(tempo))) {
        sentTempo_ = tempo;
        tempoSent_ = true;
        lastTempoSentMs_ = now;
    }
}

void Session::OnAudio(const std::string &hash, std::vector<uint8_t> &&pcm) {
    if (!store_.Insert(hash, pcm)) {
        BRIDGE_WARN("Audio for %s was not stored, so its part stays silent.", hash.c_str());
        return;
    }
    dirty_ = true;
}

void Session::Render(int64_t fromFrame, size_t frames, float *left, float *right) {
    if (frames == 0) {
        return;
    }
    // Assigning, not adding: this is the only source of the plugin's output, and a host is not
    // required to hand over a cleared buffer.
    std::memset(left, 0, frames * sizeof(float));
    std::memset(right, 0, frames * sizeof(float));
    if (offline_.load() && !synced_.load() && !hopeless_.load()) {
        // Only ever here on a bounce, where this thread has no deadline. In real time the check
        // above is two atomic loads and nothing more.
        WaitForSync();
    }
    // Scoped to the block on purpose. A borrow held any longer would stop the worker from ever
    // freeing the snapshot it replaced.
    TimelineBox::Borrow borrow(timeline_);
    if (!borrow) {
        return;
    }
    MixTimeline(*borrow.Get(), fromFrame, frames, left, right);
}

bool Session::WaitForSync() {
    int64_t deadline = NowMs() + kOfflineWaitMs;
    while (NowMs() < deadline) {
        if (synced_.load()) {
            return true;
        }
        if (!connected_.load()) {
            // Nobody is going to send the rest of it. A project whose editor has been closed
            // still bounces the audio it has, which is the same promise playback makes.
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    BRIDGE_WARN("Waited %d ms for the rest of the project and it did not arrive; the bounce goes "
                "on with what is held.",
                kOfflineWaitMs);
    hopeless_.store(true);
    return false;
}

void Session::NoteTransport(bool hasPosition, double seconds, bool playing, bool hasTempo,
                            double tempo) {
    hasPosition_.store(hasPosition);
    positionSeconds_.store(seconds);
    playing_.store(playing);
    hasTempo_.store(hasTempo);
    tempo_.store(tempo);
    if (playing && !wasPlaying_) {
        playbackStarted_.store(true);
    }
    wasPlaying_ = playing;
}

UiState Session::UiCopy() const {
    UiState state;
    state.connected = connected_.load();
    state.port = listener_.Port();
    state.unbound = unbound_.load();
    // No position while unbound: the one last known now holds another track, and the window
    // must neither select nor describe it.
    state.trackNo = state.unbound ? -1 : trackNo_.load();
    state.hasTempo = hasTempo_.load();
    state.tempo = tempo_.load();
    state.playing = playing_.load();
    std::lock_guard<std::mutex> lock(uiMutex_);
    state.projectName = projectName_;
    state.projectSaved = projectSaved_;
    state.tracks = uiTracks_;
    return state;
}

}  // namespace bridge
