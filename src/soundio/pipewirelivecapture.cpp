#include "soundio/pipewirelivecapture.h"

#include <pipewire/extensions/metadata.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include <QCoreApplication>
#include <QScopeGuard>
#include <algorithm>
#include <cstring>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "soundio/livedeckbuffer.h"

namespace {
constexpr auto kCaptureName = "Mixxx Live Deck Capture";
}

class PipewireLiveCapture::Impl {
  public:
    struct Port {
        uint32_t node;
        bool input;
        QString channel;
        bool monitor;
        quint64 serial;
    };
    struct Node {
        Source source;
        bool sink;
    };
    struct Link {
        uint32_t output;
        uint32_t input;
        bool passive;
    };
    struct SavedLink {
        Link link;
        quint64 outputSerial;
        quint64 inputSerial;
    };
    struct MetadataValue {
        QByteArray type;
        QByteArray value;
    };

    Impl() {
        pw_init(nullptr, nullptr);
        loop = pw_thread_loop_new("MixxxLiveDeck", nullptr);
        if (!loop) {
            return;
        }
        context = pw_context_new(pw_thread_loop_get_loop(loop), nullptr, 0);
        if (!context) {
            return;
        }
        core = pw_context_connect(context, nullptr, 0);
        if (!core) {
            return;
        }
        registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
        if (!registry) {
            return;
        }
        pw_core_add_listener(core, &coreHook, &coreEvents, this);
        pw_registry_add_listener(registry, &registryHook, &registryEvents, this);
        started = pw_thread_loop_start(loop) == 0;
    }

    ~Impl() {
        if (started) {
            pw_thread_loop_lock(loop);
            restoreRouting();
            pw_thread_loop_unlock(loop);
            pw_thread_loop_stop(loop);
        }
        for (auto* link : proxies) {
            pw_proxy_destroy(link);
        }
        if (stream) {
            pw_stream_destroy(stream);
        }
        if (registry) {
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry));
        }
        if (metadata) {
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(metadata));
        }
        if (core) {
            pw_core_disconnect(core);
        }
        if (context) {
            pw_context_destroy(context);
        }
        if (loop) {
            pw_thread_loop_destroy(loop);
        }
        pw_deinit();
    }

    bool sync() {
        syncSeq = pw_core_sync(core, PW_ID_CORE, 0);
        timespec deadline{};
        if (syncSeq < 0 || pw_thread_loop_get_time(loop, &deadline, 500000000) != 0) {
            return false;
        }
        while (syncSeq >= 0) {
            if (pw_thread_loop_timed_wait_full(loop, &deadline) != 0) {
                return false;
            }
        }
        return true;
    }

    template<typename Check>
    bool waitFor(Check check) {
        timespec deadline{};
        if (pw_thread_loop_get_time(loop, &deadline, 600000000) != 0) {
            return false;
        }
        while (!check()) {
            if (pw_thread_loop_timed_wait_full(loop, &deadline) != 0) {
                return check();
            }
        }
        return true;
    }

    std::pair<uint32_t, uint32_t> stereo(uint32_t node, bool input, bool monitor) const {
        uint32_t left = 0, right = 0, mono = 0;
        size_t count = 0;
        for (const auto& [id, port] : ports) {
            if (port.node != node || port.input != input ||
                    (!input && port.monitor != monitor)) {
                continue;
            }
            ++count;
            mono = id;
            if (port.channel == QStringLiteral("FL")) {
                left = id;
            } else if (port.channel == QStringLiteral("FR")) {
                right = id;
            }
        }
        return count == 1 && !input ? std::pair{mono, mono} : std::pair{left, right};
    }

    bool sourceAllowed(uint32_t id) const {
        for (const auto& [linkId, link] : links) {
            Q_UNUSED(linkId);
            const auto from = ports.find(link.output);
            const auto to = ports.find(link.input);
            if (from != ports.end() && to != ports.end() &&
                    to->second.node == id && mixxxNodes.contains(from->second.node)) {
                return false;
            }
        }
        return true;
    }

    bool linked() const {
        for (const auto& [out, in] : route) {
            if (!ports.contains(out) || !ports.contains(in) ||
                    std::none_of(links.begin(), links.end(), [out, in](const auto& entry) {
                        return entry.second.output == out && entry.second.input == in;
                    })) {
                return false;
            }
        }
        return !route.empty() && sourceAllowed(sourceId) &&
                (!moved || directLinks().empty());
    }

    std::vector<std::pair<uint32_t, Link>> directLinks() const {
        std::vector<std::pair<uint32_t, Link>> result;
        for (const auto& [id, link] : links) {
            const auto from = ports.find(link.output);
            const auto to = ports.find(link.input);
            if (from != ports.end() && to != ports.end() &&
                    from->second.node == sourceId && to->second.node != captureId) {
                result.emplace_back(id, link);
            }
        }
        return result;
    }

    void restoreRouting() {
        if (!moved) {
            return;
        }
        moved = false;
        const auto source = nodes.find(sourceId);
        if (source == nodes.end() || source->second.source.serial != sourceSerial) {
            return;
        }
        if (metadata) {
            const auto key = std::pair{sourceId, QByteArray("target.object")};
            const auto current = targets.find(key);
            if (current != targets.end() && current->second.value == chosenTarget) {
                pw_metadata_set_property(metadata, sourceId, "target.object",
                        previousTarget ? previousTarget->type.constData() : nullptr,
                        previousTarget ? previousTarget->value.constData() : nullptr);
                sync();
            } else if (current != targets.end()) {
                return;
            }
        }
        const auto restorable = [this](const SavedLink& saved) {
            const auto from = ports.find(saved.link.output);
            const auto to = ports.find(saved.link.input);
            return from != ports.end() && to != ports.end() &&
                    from->second.serial == saved.outputSerial &&
                    to->second.serial == saved.inputSerial;
        };
        const auto exists = [this](const SavedLink& saved) {
            return std::any_of(links.begin(), links.end(), [&saved](const auto& entry) {
                return entry.second.output == saved.link.output &&
                        entry.second.input == saved.link.input;
            });
        };
        waitFor([&] {
            return std::all_of(originalLinks.begin(), originalLinks.end(),
                    [&](const auto& saved) { return !restorable(saved) || exists(saved); });
        });
        for (const auto& saved : originalLinks) {
            if (restorable(saved) && !exists(saved)) {
                createLink(saved.link.output, saved.link.input, true, saved.link.passive);
            }
        }
        sync();
    }

    bool createLink(uint32_t out, uint32_t in, bool linger = false, bool passive = false) {
        auto* props = pw_properties_new(nullptr, nullptr);
        if (!props) {
            return false;
        }
        pw_properties_setf(props, PW_KEY_LINK_OUTPUT_NODE, "%u", ports.at(out).node);
        pw_properties_setf(props, PW_KEY_LINK_INPUT_NODE, "%u", ports.at(in).node);
        pw_properties_setf(props, PW_KEY_LINK_OUTPUT_PORT, "%u", out);
        pw_properties_setf(props, PW_KEY_LINK_INPUT_PORT, "%u", in);
        if (linger) {
            pw_properties_set(props, PW_KEY_OBJECT_LINGER, "true");
        }
        if (passive) {
            pw_properties_set(props, PW_KEY_LINK_PASSIVE, "true");
        }
        auto* proxy = static_cast<pw_proxy*>(pw_core_create_object(core, "link-factory",
                PW_TYPE_INTERFACE_Link, PW_VERSION_LINK, &props->dict, 0));
        pw_properties_free(props);
        if (!proxy) {
            return false;
        }
        if (!linger) {
            route.emplace_back(out, in);
        }
        proxies.push_back(proxy);
        return true;
    }

    static void global(void* data, uint32_t id, uint32_t, const char* type,
            uint32_t, const spa_dict* props) {
        if (!props) {
            return;
        }
        auto& self = *static_cast<Impl*>(data);
        const auto value = [props](const char* key) {
            return QString::fromUtf8(spa_dict_lookup(props, key));
        };
        if (std::strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
            const QString mediaClass = value(PW_KEY_MEDIA_CLASS);
            const QString app = value(PW_KEY_APP_NAME);
            const QString name = value(PW_KEY_NODE_NAME);
            const QString description = value(PW_KEY_NODE_DESCRIPTION);
            self.nodeSerials.insert_or_assign(id, value(PW_KEY_OBJECT_SERIAL).toULongLong());
            if (name.contains("Mixxx", Qt::CaseInsensitive) ||
                    app.contains("Mixxx", Qt::CaseInsensitive)) {
                self.mixxxNodes.emplace(id, true);
                return;
            }
            const bool application = mediaClass == QStringLiteral("Stream/Output/Audio");
            const bool sink = mediaClass == QStringLiteral("Audio/Sink");
            if (application || sink || mediaClass.startsWith(QStringLiteral("Audio/Source"))) {
                self.nodes.insert_or_assign(id,
                        Node{{id, value(PW_KEY_OBJECT_SERIAL).toULongLong(),
                                     application && !app.isEmpty() ? app :
                                             (description.isEmpty() ? name : description),
                                     application},
                                sink});
            }
        } else if (std::strcmp(type, PW_TYPE_INTERFACE_Port) == 0) {
            self.ports.insert_or_assign(id,
                    Port{value(PW_KEY_NODE_ID).toUInt(),
                            value(PW_KEY_PORT_DIRECTION) == QStringLiteral("in"),
                            value(PW_KEY_AUDIO_CHANNEL),
                            value(PW_KEY_PORT_MONITOR) == QStringLiteral("true"),
                            value(PW_KEY_OBJECT_SERIAL).toULongLong()});
        } else if (std::strcmp(type, PW_TYPE_INTERFACE_Link) == 0) {
            self.links.insert_or_assign(id,
                    Link{value(PW_KEY_LINK_OUTPUT_PORT).toUInt(),
                            value(PW_KEY_LINK_INPUT_PORT).toUInt(),
                            value(PW_KEY_LINK_PASSIVE) == QStringLiteral("true")});
        } else if (std::strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0 &&
                value("metadata.name") == QStringLiteral("default") && !self.metadata) {
            self.metadata = static_cast<pw_metadata*>(pw_registry_bind(
                    self.registry, id, PW_TYPE_INTERFACE_Metadata, PW_VERSION_METADATA, 0));
            if (self.metadata) {
                pw_metadata_add_listener(self.metadata, &self.metadataHook, &metadataEvents, &self);
            }
        }
        pw_thread_loop_signal(self.loop, false);
    }

    static void remove(void* data, uint32_t id) {
        auto& self = *static_cast<Impl*>(data);
        self.nodes.erase(id);
        self.nodeSerials.erase(id);
        self.mixxxNodes.erase(id);
        self.ports.erase(id);
        self.links.erase(id);
        pw_thread_loop_signal(self.loop, false);
    }

    static void done(void* data, uint32_t id, int seq) {
        auto& self = *static_cast<Impl*>(data);
        if (id == PW_ID_CORE && seq == self.syncSeq) {
            self.syncSeq = -1;
            pw_thread_loop_signal(self.loop, false);
        }
    }

    static int metadataProperty(void* data, uint32_t id, const char* key,
            const char* type, const char* value) {
        auto& self = *static_cast<Impl*>(data);
        if (!key) {
            std::erase_if(self.targets, [id](const auto& entry) { return entry.first.first == id; });
        } else if (QByteArray(key) == "target.object") {
            const auto mapKey = std::pair{id, QByteArray(key)};
            if (value) {
                self.targets.insert_or_assign(mapKey, MetadataValue{type, value});
            } else {
                self.targets.erase(mapKey);
            }
        }
        pw_thread_loop_signal(self.loop, false);
        return 0;
    }

    static void state(void* data, pw_stream_state, pw_stream_state, const char*) {
        auto& self = *static_cast<Impl*>(data);
        pw_thread_loop_signal(self.loop, false);
    }

    static void process(void* data) {
        auto& self = *static_cast<Impl*>(data);
        auto* buffer = pw_stream_dequeue_buffer(self.stream);
        if (!buffer) {
            return;
        }
        if (buffer->buffer->n_datas == 1 && self.buffer) {
            auto& audio = buffer->buffer->datas[0];
            if (audio.data && audio.chunk && audio.chunk->offset <= audio.maxsize &&
                    !(audio.chunk->flags & SPA_CHUNK_FLAG_CORRUPTED)) {
                const auto offset = audio.chunk->offset;
                const auto bytes = std::min(audio.chunk->size, audio.maxsize - offset);
                if (offset % alignof(CSAMPLE) == 0) {
                    self.buffer->write(
                            reinterpret_cast<const CSAMPLE*>(
                                    static_cast<const uint8_t*>(audio.data) + offset),
                            bytes / (2 * sizeof(CSAMPLE)));
                }
            }
        }
        pw_stream_queue_buffer(self.stream, buffer);
    }

    static constexpr auto coreEvents = [] {
        pw_core_events events{};
        events.version = PW_VERSION_CORE_EVENTS;
        events.done = done;
        return events;
    }();
    static constexpr pw_registry_events registryEvents{
            .version = PW_VERSION_REGISTRY_EVENTS, .global = global, .global_remove = remove};
    static constexpr pw_metadata_events metadataEvents{
            .version = PW_VERSION_METADATA_EVENTS, .property = metadataProperty};
    static constexpr auto streamEvents = [] {
        pw_stream_events events{};
        events.version = PW_VERSION_STREAM_EVENTS;
        events.state_changed = state;
        events.process = process;
        return events;
    }();

    pw_thread_loop* loop = nullptr;
    pw_context* context = nullptr;
    pw_core* core = nullptr;
    pw_registry* registry = nullptr;
    pw_metadata* metadata = nullptr;
    pw_stream* stream = nullptr;
    spa_hook coreHook{};
    spa_hook registryHook{};
    spa_hook streamHook{};
    spa_hook metadataHook{};
    bool started = false;
    int syncSeq = -1;
    uint32_t sourceId = 0;
    uint32_t captureId = PW_ID_ANY;
    quint64 sourceSerial = 0;
    bool moved = false;
    QByteArray chosenTarget;
    std::optional<MetadataValue> previousTarget;
    std::shared_ptr<LiveDeckBuffer> buffer;
    std::map<uint32_t, Node> nodes;
    std::map<uint32_t, quint64> nodeSerials;
    std::map<std::pair<uint32_t, QByteArray>, MetadataValue> targets;
    std::map<uint32_t, bool> mixxxNodes;
    std::map<uint32_t, Port> ports;
    std::map<uint32_t, Link> links;
    std::vector<std::pair<uint32_t, uint32_t>> route;
    std::vector<pw_proxy*> proxies;
    std::vector<SavedLink> originalLinks;
};

PipewireLiveCapture::PipewireLiveCapture()
        : m_impl(std::make_unique<Impl>()) {
}

PipewireLiveCapture::~PipewireLiveCapture() = default;

QList<PipewireLiveCapture::Source> PipewireLiveCapture::sources() {
    QList<Source> sources;
    auto& p = *m_impl;
    if (!p.started) {
        return sources;
    }
    pw_thread_loop_lock(p.loop);
    const auto unlock = qScopeGuard([&] { pw_thread_loop_unlock(p.loop); });
    if (p.sync()) {
        for (const auto& [id, node] : p.nodes) {
            const auto [left, right] = p.stereo(id, false, node.sink);
            if (node.source.serial && left && right && p.sourceAllowed(id)) {
                sources.append(node.source);
            }
        }
    }
    return sources;
}

QString PipewireLiveCapture::open(
        uint32_t node, quint64 serial, std::shared_ptr<LiveDeckBuffer> buffer) {
    const auto tr = [](const char* text) {
        return QCoreApplication::translate("PipewireLiveCapture", text);
    };
    auto& p = *m_impl;
    if (!p.started || !buffer) {
        return tr("PipeWire capture is unavailable.");
    }
    pw_thread_loop_lock(p.loop);
    const auto unlock = qScopeGuard([&] { pw_thread_loop_unlock(p.loop); });
    const auto found = p.nodes.find(node);
    if (found == p.nodes.end() || found->second.source.serial != serial ||
            !p.sourceAllowed(node)) {
        return tr("This source is no longer available.");
    }
    const auto [left, right] = p.stereo(node, false, found->second.sink);
    const bool application = found->second.source.application;
    if (!left || !right) {
        return tr("This source has no usable audio ports.");
    }
    p.stream = pw_stream_new(p.core, kCaptureName,
            pw_properties_new(PW_KEY_NODE_NAME, kCaptureName,
                    PW_KEY_APP_NAME, "Mixxx",
                    PW_KEY_MEDIA_CLASS, application ? "Audio/Sink" : "Stream/Input/Audio",
                    PW_KEY_MEDIA_TYPE, "Audio",
                    PW_KEY_MEDIA_CATEGORY, "Capture",
                    PW_KEY_NODE_VIRTUAL, "true",
                    PW_KEY_PRIORITY_SESSION, "0",
                    PW_KEY_NODE_DONT_RECONNECT, "true", nullptr));
    if (!p.stream) {
        return tr("PipeWire could not create the capture stream.");
    }
    buffer->discard();
    p.buffer = std::move(buffer);
    p.sourceId = node;
    p.sourceSerial = serial;
    pw_stream_add_listener(p.stream, &p.streamHook, &Impl::streamEvents, &p);
    uint8_t storage[256];
    spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
    spa_audio_info_raw info{};
    info.format = SPA_AUDIO_FORMAT_F32;
    info.rate = kCaptureRate;
    info.channels = 2;
    info.position[0] = SPA_AUDIO_CHANNEL_FL;
    info.position[1] = SPA_AUDIO_CHANNEL_FR;
    const spa_pod* format = spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info);
    if (pw_stream_connect(p.stream, PW_DIRECTION_INPUT, PW_ID_ANY, PW_STREAM_FLAG_MAP_BUFFERS,
                &format, 1) != 0 ||
            !p.waitFor([&] {
                const auto id = pw_stream_get_node_id(p.stream);
                const auto [inLeft, inRight] = p.stereo(id, true, false);
                return inLeft && inRight;
            })) {
        return tr("The PipeWire capture ports did not become ready.");
    }
    const auto current = p.nodes.find(node);
    if (current == p.nodes.end() || current->second.source.serial != serial ||
            p.stereo(node, false, current->second.sink) != std::pair{left, right}) {
        return tr("This source is no longer available.");
    }
    p.captureId = pw_stream_get_node_id(p.stream);
    const auto [inLeft, inRight] = p.stereo(p.captureId, true, false);
    if (application) {
        const auto captureSerial = p.nodeSerials.find(p.captureId);
        if (!p.metadata || captureSerial == p.nodeSerials.end() || !captureSerial->second ||
                !p.sync()) {
            return tr("The session manager could not move this app into Mixxx.");
        }
        for (const auto& entry : p.directLinks()) {
            const auto& link = entry.second;
            p.originalLinks.push_back({link,
                    p.ports.at(link.output).serial, p.ports.at(link.input).serial});
        }
        if (const auto old = p.targets.find({node, QByteArray("target.object")});
                old != p.targets.end()) {
            p.previousTarget = old->second;
        }
        p.chosenTarget = QByteArray::number(captureSerial->second);
        if (pw_metadata_set_property(p.metadata, node, "target.object", "Spa:Id",
                    p.chosenTarget.constData()) < 0) {
            return tr("The session manager refused to move this app into Mixxx.");
        }
        p.moved = true;
        p.route = {{left, inLeft}, {right, inRight}};
        const auto captured = [&] {
            return std::all_of(p.route.begin(), p.route.end(), [&](const auto& pair) {
                return std::any_of(p.links.begin(), p.links.end(), [&](const auto& entry) {
                    return entry.second.output == pair.first && entry.second.input == pair.second;
                });
            });
        };
        if (!p.waitFor(captured)) {
            return tr("The app did not move to Mixxx. Its previous routes were restored.");
        }
        for (const auto& entry : p.directLinks()) {
            const auto& link = entry.second;
            const bool known = std::any_of(p.originalLinks.begin(), p.originalLinks.end(),
                    [&](const auto& saved) {
                        return link.output == saved.link.output && link.input == saved.link.input &&
                                p.ports.at(link.output).serial == saved.outputSerial &&
                                p.ports.at(link.input).serial == saved.inputSerial;
                    });
            if (!known || pw_registry_destroy(p.registry, entry.first) < 0) {
                return tr("An existing app route could not be disconnected.");
            }
        }
        if (!p.waitFor([&] { return p.linked(); })) {
            return tr("An existing app route could not be disconnected.");
        }
        return {};
    }
    if (!p.createLink(left, inLeft) || !p.createLink(right, inRight) ||
            !p.waitFor([&] { return p.linked(); })) {
        return tr("PipeWire could not connect both channels.");
    }
    return {};
}

bool PipewireLiveCapture::connected() {
    auto& p = *m_impl;
    pw_thread_loop_lock(p.loop);
    const bool connected = p.linked() &&
            pw_stream_get_state(p.stream, nullptr) > PW_STREAM_STATE_UNCONNECTED;
    pw_thread_loop_unlock(p.loop);
    return connected;
}
