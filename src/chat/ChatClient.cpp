#include "ChatClient.h"

#include "../utils/HttpClient.h"
#include "../utils/Logger.h"

#include <ixwebsocket/IXWebSocket.h>
#include <ixwebsocket/IXWebSocketMessage.h>
#include <ixwebsocket/IXWebSocketMessageType.h>
#if defined(_WIN32) && defined(ENABLE_HTTPS)
#include "../utils/HttpClientTls.h" // windowsTrustPem() (#130)
#endif
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <sstream>

namespace
{
// The chat base URL is accepted in any of four schemes: ws://, wss://,
// http://, https://. The user types whatever feels natural; we
// normalize internally to ws/wss for the WebSocket dial and http/
// https for the REST resolve / history endpoints.
std::string deriveHttpFromWs(const std::string &any)
{
    if (any.rfind("wss://",   0) == 0) return "https://" + any.substr(6);
    if (any.rfind("ws://",    0) == 0) return "http://"  + any.substr(5);
    if (any.rfind("https://", 0) == 0) return any;
    if (any.rfind("http://",  0) == 0) return any;
    return any;
}

std::string deriveWsFromHttp(const std::string &any)
{
    if (any.rfind("https://", 0) == 0) return "wss://" + any.substr(8);
    if (any.rfind("http://",  0) == 0) return "ws://"  + any.substr(7);
    if (any.rfind("wss://",   0) == 0) return any;
    if (any.rfind("ws://",    0) == 0) return any;
    return any;
}

// Whitelist-safe substitution for a streamId in a URL path. Stream IDs
// from the directory are already short hex, but a malformed value (from
// /meta on an old / hostile host) shouldn't be able to inject path
// segments or query separators into our REST URL.
std::string sanitizeStreamId(const std::string &in)
{
    std::string out;
    out.reserve(in.size());
    for (char c : in)
    {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (ok) out.push_back(c);
    }
    return out;
}
}

ChatClient::ChatClient() = default;

ChatClient::~ChatClient()
{
    disconnect();
}

void ChatClient::setBaseUrl(const std::string &baseUrl)
{
    std::string streamId;
    std::string nickname;
    bool        reconnect = false;
    {
        std::lock_guard<std::mutex> lk(m_mu);
        if (m_baseUrl == baseUrl) return;
        m_baseUrl = baseUrl;
        streamId  = m_streamId;
        nickname  = m_nickname;
        reconnect = !streamId.empty() && m_state != State::Idle;
    }
    if (reconnect)
    {
        disconnect();
        connect(streamId, nickname);
    }
}

std::string ChatClient::getBaseUrl() const
{
    std::lock_guard<std::mutex> lk(m_mu);
    return m_baseUrl;
}

void ChatClient::setClientId(const std::string &clientId)
{
    std::lock_guard<std::mutex> lk(m_mu);
    m_clientId = clientId;
}

bool ChatClient::listPublicRooms(int limit,
                                 std::vector<ListedRoom> &out,
                                 std::string &outError)
{
    out.clear();
    std::string baseUrl;
    {
        std::lock_guard<std::mutex> lk(m_mu);
        baseUrl = m_baseUrl;
    }
    if (baseUrl.empty())
    {
        outError = "no chat base URL configured";
        return false;
    }
    const std::string url = deriveHttpFromWs(baseUrl) +
                            "/rooms?limit=" + std::to_string(limit);
    auto resp = HttpClient::send(HttpClient::Method::GET, url, "", 5000);
    if (!resp.ok || resp.statusCode != 200)
    {
        outError = resp.error.empty() ? ("HTTP " + std::to_string(resp.statusCode))
                                      : resp.error;
        return false;
    }
    try
    {
        const auto j  = nlohmann::json::parse(resp.body);
        const auto rs = j.at("data").value("rooms", nlohmann::json::array());
        for (const auto &r : rs)
        {
            ListedRoom lr;
            lr.roomId           = r.value("room_id",           std::string{});
            lr.kind             = r.value("kind",              std::string{});
            lr.slug             = r.value("slug",              std::string{});
            lr.title            = r.value("title",             std::string{});
            lr.hasPassword      = r.value("has_password",      false);
            lr.isStreamRoom     = r.value("is_stream_room",    false);
            lr.participantCount = r.value("participant_count", 0);
            lr.createdAtMs      = r.value("created_at_ms",     int64_t{0});
            out.push_back(std::move(lr));
        }
    }
    catch (const std::exception &e)
    {
        outError = std::string("parse: ") + e.what();
        return false;
    }
    return true;
}

std::string ChatClient::getClientId() const
{
    std::lock_guard<std::mutex> lk(m_mu);
    return m_clientId;
}

void ChatClient::connect(const std::string &streamId,
                         const std::string &nickname,
                         bool               asHost)
{
    if (streamId.empty()) return;
    // #84 — profile gate: the server rejects empty nicknames anyway,
    // but we'd rather avoid the round-trip-then-close cycle and
    // leave the OSD able to render a friendly "set up your profile"
    // CTA while we're stuck without an identity. State stays Idle
    // so the UI gate (snap.state == Idle + non-empty target) fires.
    if (nickname.empty()) return;

    {
        std::lock_guard<std::mutex> lk(m_mu);
        const bool sameTarget = (m_streamId == streamId) &&
                                (m_slug.empty()) &&
                                (m_nickname == nickname) &&
                                (m_asHost   == asHost) &&
                                (m_state == State::Connected ||
                                 m_state == State::Connecting ||
                                 m_state == State::Resolving);
        if (sameTarget) return;
    }

    disconnect();

    {
        std::lock_guard<std::mutex> lk(m_mu);
        m_streamId        = streamId;
        m_slug.clear();
        m_nickname        = nickname;
        m_password.clear(); // stream-linked rooms don't carry passwords
        m_asHost          = asHost;
        m_iAmHost         = false;
        m_messages.clear();
        m_participants.clear();
        m_myParticipantId.clear();
        m_hostParticipantId.clear();
        m_roomId.clear();
        m_roomTitle.clear();
        m_ownerClientId.clear();
        m_iAmOwner        = false;
        m_helloSent       = false;
        m_helloAcked      = false;
        m_unreadCount     = 0;
        m_lastError.clear();
        m_stopRequested.store(false);
        setStateLocked(State::Resolving);
    }

    m_resolverRunning.store(true);
    m_resolver = std::thread(&ChatClient::resolveAndConnect, this);
}

void ChatClient::connectBySlug(const std::string &slug,
                               const std::string &nickname,
                               const std::string &password,
                               const std::string &ownerSecret)
{
    if (slug.empty()) return;
    if (nickname.empty()) return; // same profile gate as connect()

    {
        std::lock_guard<std::mutex> lk(m_mu);
        const bool sameTarget = (m_slug == slug) &&
                                (m_streamId.empty()) &&
                                (m_nickname == nickname) &&
                                (!m_asHost) &&
                                (m_state == State::Connected ||
                                 m_state == State::Connecting ||
                                 m_state == State::Resolving);
        if (sameTarget) return;
    }

    disconnect();

    {
        std::lock_guard<std::mutex> lk(m_mu);
        m_slug            = slug;
        m_streamId.clear();
        m_nickname        = nickname;
        m_password        = password;
        m_ownerSecret     = ownerSecret;
        m_asHost          = false;
        m_iAmHost         = false;
        m_messages.clear();
        m_participants.clear();
        m_myParticipantId.clear();
        m_hostParticipantId.clear();
        m_roomId.clear();
        m_roomTitle.clear();
        m_ownerClientId.clear();
        m_iAmOwner        = false;
        m_helloSent       = false;
        m_helloAcked      = false;
        m_unreadCount     = 0;
        m_lastError.clear();
        m_stopRequested.store(false);
        setStateLocked(State::Resolving);
    }

    m_resolverRunning.store(true);
    m_resolver = std::thread(&ChatClient::resolveAndConnect, this);
}

void ChatClient::disconnect()
{
    m_stopRequested.store(true);
    joinResolver();
    stopSession();
    {
        std::lock_guard<std::mutex> lk(m_mu);
        m_helloSent  = false;
        m_helloAcked = false;
        if (m_state != State::Error) setStateLocked(State::Idle);
    }
}

void ChatClient::joinResolver()
{
    if (m_resolver.joinable()) m_resolver.join();
    m_resolverRunning.store(false);
}

void ChatClient::stopSession()
{
    if (m_ws)
    {
        try { m_ws->stop(); } catch (...) {}
        m_ws.reset();
    }
}

void ChatClient::resolveAndConnect()
{
    std::string baseUrl;
    std::string streamId;
    std::string slug;
    {
        std::lock_guard<std::mutex> lk(m_mu);
        baseUrl  = m_baseUrl;
        streamId = sanitizeStreamId(m_streamId);
        slug     = sanitizeStreamId(m_slug); // same charset whitelist
    }

    if (baseUrl.empty() || (streamId.empty() && slug.empty()))
    {
        std::lock_guard<std::mutex> lk(m_mu);
        setErrorLocked("missing baseUrl or target (streamId/slug)");
        return;
    }

    const std::string httpBase = deriveHttpFromWs(baseUrl);
    const std::string resolveUrl = !slug.empty()
        ? httpBase + "/rooms/by-slug/"   + slug
        : httpBase + "/rooms/by-stream/" + streamId;

    auto resp = HttpClient::send(HttpClient::Method::GET, resolveUrl, "", 5000);
    if (m_stopRequested.load()) return;

    if (!resp.ok || resp.statusCode != 200)
    {
        std::lock_guard<std::mutex> lk(m_mu);
        setErrorLocked("resolve failed: " +
                       (resp.error.empty() ? std::to_string(resp.statusCode) : resp.error));
        return;
    }

    std::string roomId;
    std::string roomTitle;
    try
    {
        auto j = nlohmann::json::parse(resp.body);
        const auto data = j.value("data", nlohmann::json::object());
        roomId    = data.value("room_id", std::string{});
        roomTitle = data.value("title",   std::string{}); // both by-stream and by-slug return it
    }
    catch (const std::exception &e)
    {
        std::lock_guard<std::mutex> lk(m_mu);
        setErrorLocked(std::string("resolve parse: ") + e.what());
        return;
    }
    if (roomId.empty())
    {
        std::lock_guard<std::mutex> lk(m_mu);
        setErrorLocked("resolve returned empty room_id");
        return;
    }

    {
        std::lock_guard<std::mutex> lk(m_mu);
        m_roomId    = roomId;
        m_roomTitle = roomTitle;
    }

    // Seed history before opening the WS so the panel can show
    // backlog the moment the user opens it. Failure here is
    // non-fatal — an empty history still renders fine.
    fetchHistory(roomId);
    if (m_stopRequested.load()) return;

    // Open the WS. IXWebSocket runs its own thread; we just register
    // the callback and call start().
    const std::string wsUrl = deriveWsFromHttp(baseUrl) + "/ws?room=" + roomId;
    {
        std::lock_guard<std::mutex> lk(m_mu);
        setStateLocked(State::Connecting);
    }

    auto ws = std::make_unique<ix::WebSocket>();
    ws->setUrl(wsUrl);
    ws->disablePerMessageDeflate(); // matches server (USE_ZLIB=OFF)
    // Built-in retry: capped exponential backoff. 1 s..30 s mirrors
    // what the chat protocol doc says clients should do.
    ws->setMinWaitBetweenReconnectionRetries(1000);
    ws->setMaxWaitBetweenReconnectionRetries(30000);
    ws->enableAutomaticReconnection();
    ws->setHandshakeTimeout(5);
#if defined(_WIN32) && defined(ENABLE_HTTPS)
    // #130 — IXWebSocket needs Winsock started (we never called
    // ix::initNetSystem); share the HttpClient's process-wide init.
    httpinternal::ensureNetInit();
    // #130 — IXWebSocket's "SYSTEM" CA mode on Windows only copies the
    // current user's ROOT store, which often lacks ISRG Root X1/X2.
    // Hand it the same trust set the HttpClient uses (bundled Mozilla
    // CAs + OS ROOT/CA stores) as an in-memory PEM.
    {
        std::string pem = httpinternal::windowsTrustPem();
        if (!pem.empty())
        {
            ix::SocketTLSOptions tls;
            tls.caFile = std::move(pem);
            ws->setTLSOptions(tls);
        }
    }
#endif

    ws->setOnMessageCallback(
        [this](const std::unique_ptr<ix::WebSocketMessage> &m)
        {
            if (m) onMessage(*m);
        });

    m_ws = std::move(ws);
    m_ws->start();
    // Past this point all I/O happens on the IX thread.
}

bool ChatClient::fetchHistory(const std::string &roomId)
{
    std::string baseUrl;
    {
        std::lock_guard<std::mutex> lk(m_mu);
        baseUrl = m_baseUrl;
    }
    const std::string url = deriveHttpFromWs(baseUrl) +
                            "/rooms/" + roomId + "/history?limit=50";
    auto resp = HttpClient::send(HttpClient::Method::GET, url, "", 5000);
    if (!resp.ok || resp.statusCode != 200) return false;

    try
    {
        auto j = nlohmann::json::parse(resp.body);
        auto messages = j.at("data").at("messages");
        std::vector<Message> seed;
        seed.reserve(messages.size());
        for (const auto &m : messages)
        {
            Message out;
            out.id            = m.value("id", std::string{});
            out.participantId = m.value("participant_id", std::string{});
            out.nickname      = m.value("nickname", std::string{});
            out.body          = m.value("body", std::string{});
            out.postedAtMs    = m.value("posted_at_ms", int64_t{0});
            out.deleted       = m.value("deleted", false);
            out.host          = m.value("is_host",  false);
            out.owner         = m.value("is_owner", false);
            seed.push_back(std::move(out));
        }
        // The history endpoint returns newest-first; we want oldest
        // first so the UI scrolls naturally.
        std::sort(seed.begin(), seed.end(),
                  [](const Message &a, const Message &b)
                  { return a.postedAtMs < b.postedAtMs; });

        std::lock_guard<std::mutex> lk(m_mu);
        for (auto &m : seed) m_messages.push_back(std::move(m));
        while (m_messages.size() > kMaxMessages) m_messages.pop_front();
        return true;
    }
    catch (const std::exception &e)
    {
        LOG_WARN(std::string("ChatClient: history parse failed: ") + e.what());
        return false;
    }
}

void ChatClient::onMessage(const ix::WebSocketMessage &msg)
{
    switch (msg.type)
    {
        case ix::WebSocketMessageType::Open:
        {
            // Send hello. If the server doesn't ack within HelloTimeout
            // it closes us — IXWebSocket reconnects automatically and
            // we re-send on the next Open.
            std::string nick;
            bool        asHost = false;
            {
                std::lock_guard<std::mutex> lk(m_mu);
                nick         = m_nickname;
                asHost       = m_asHost;
                m_helloSent  = false;
                m_helloAcked = false;
                setStateLocked(State::Connecting);
            }
            std::string clientId;
            std::string password;
            std::string ownerSecret;
            {
                std::lock_guard<std::mutex> lk(m_mu);
                clientId    = m_clientId;
                password    = m_password;
                ownerSecret = m_ownerSecret;
            }
            nlohmann::json helloPayload = { {"nickname", nick} };
            if (asHost)               helloPayload["role"]         = "host";
            if (!clientId.empty())    helloPayload["client_id"]    = clientId;
            if (!password.empty())    helloPayload["password"]     = password;
            if (!ownerSecret.empty()) helloPayload["owner_secret"] = ownerSecret;
            nlohmann::json hello = {
                {"kind",  "hello"},
                {"hello", helloPayload},
            };
            try
            {
                m_ws->sendText(hello.dump());
                std::lock_guard<std::mutex> lk(m_mu);
                m_helloSent = true;
            }
            catch (const std::exception &e)
            {
                LOG_WARN(std::string("ChatClient: hello send failed: ") + e.what());
            }
            break;
        }
        case ix::WebSocketMessageType::Message:
            handleFrame(msg.str);
            break;
        case ix::WebSocketMessageType::Close:
        {
            std::lock_guard<std::mutex> lk(m_mu);
            m_helloAcked = false;
            // If the user asked us to disconnect, stay Idle. Otherwise
            // IXWebSocket will reconnect — surface Reconnecting.
            if (!m_stopRequested.load() && m_state != State::Error)
            {
                setStateLocked(State::Reconnecting);
            }
            break;
        }
        case ix::WebSocketMessageType::Error:
        {
            std::lock_guard<std::mutex> lk(m_mu);
            // Transport-level errors keep the auto-reconnect loop
            // alive; we surface Reconnecting and stash the error so
            // the UI has something to show.
            m_lastError = msg.errorInfo.reason;
            if (!m_stopRequested.load() && m_state != State::Error)
            {
                setStateLocked(State::Reconnecting);
            }
            break;
        }
        default:
            break;
    }
}

void ChatClient::handleFrame(const std::string &payload)
{
    nlohmann::json j;
    try
    {
        j = nlohmann::json::parse(payload);
    }
    catch (const std::exception &e)
    {
        LOG_WARN(std::string("ChatClient: bad WS frame: ") + e.what());
        return;
    }

    const std::string kind = j.value("kind", std::string{});

    if (kind == "welcome")
    {
        const auto w = j.value("welcome", nlohmann::json::object());
        std::lock_guard<std::mutex> lk(m_mu);
        m_myParticipantId   = w.value("participant_id", std::string{});
        m_iAmHost           = w.value("is_host", false);
        m_hostParticipantId = w.value("host_participant_id", std::string{});
        m_iAmOwner          = w.value("is_owner", false);
        m_ownerClientId     = w.value("owner_client_id", std::string{});
        m_helloAcked        = true;
        setStateLocked(State::Connected);
        m_lastError.clear();
        // Backfill is_host on any history messages we seeded before
        // the welcome arrived (REST history will carry is_host on
        // its own, but in older deployments it might not — defensive).
        if (!m_hostParticipantId.empty())
        {
            for (auto &msg : m_messages)
            {
                if (!msg.host && msg.participantId == m_hostParticipantId)
                {
                    msg.host = true;
                }
            }
        }
    }
    else if (kind == "room_state")
    {
        const auto rs    = j.value("room_state", nlohmann::json::object());
        const auto plist = rs.value("participants", nlohmann::json::array());
        std::vector<Participant> ps;
        ps.reserve(plist.size());
        for (const auto &p : plist)
        {
            Participant out;
            out.id       = p.value("participant_id", std::string{});
            // room_state participants serialize "id" as well (server
            // wsParticipant uses "id", not "participant_id"). Try
            // both for tolerance against future protocol shifts.
            if (out.id.empty()) out.id = p.value("id", std::string{});
            out.nickname = p.value("nickname", std::string{});
            out.host     = p.value("is_host",  false);
            out.owner    = p.value("is_owner", false);
            ps.push_back(std::move(out));
        }
        const std::string hostId  = rs.value("host_participant_id", std::string{});
        const std::string ownerId = rs.value("owner_client_id",     std::string{});
        std::lock_guard<std::mutex> lk(m_mu);
        if (ps.size() > kMaxParticipants) ps.resize(kMaxParticipants);
        m_participants      = std::move(ps);
        m_hostParticipantId = hostId;
        if (!ownerId.empty()) m_ownerClientId = ownerId;
    }
    else if (kind == "message")
    {
        const auto m = j.value("message", nlohmann::json::object());
        Message out;
        out.id            = m.value("id", std::string{});
        out.participantId = m.value("participant_id", std::string{});
        out.nickname      = m.value("nickname", std::string{});
        out.body          = m.value("body", std::string{});
        out.postedAtMs    = m.value("posted_at_ms", int64_t{0});
        out.deleted       = m.value("deleted", false);
        out.host          = m.value("is_host",  false);
        out.owner         = m.value("is_owner", false);
        appendMessage(std::move(out));
    }
    else if (kind == "deleted")
    {
        const auto d  = j.value("deleted", nlohmann::json::object());
        const std::string mid = d.value("id", std::string{});
        std::lock_guard<std::mutex> lk(m_mu);
        for (auto &m : m_messages)
        {
            if (m.id == mid)
            {
                m.deleted = true;
                m.body    = "[message removed]";
                break;
            }
        }
    }
    else if (kind == "presence")
    {
        const auto p   = j.value("presence", nlohmann::json::object());
        const std::string event = p.value("event", std::string{});
        const std::string pid   = p.value("participant_id", std::string{});
        const std::string nick  = p.value("nickname", std::string{});
        const bool        host  = p.value("is_host",  false);
        const bool        owner = p.value("is_owner", false);
        std::lock_guard<std::mutex> lk(m_mu);
        if (event == "join")
        {
            auto it = std::find_if(m_participants.begin(), m_participants.end(),
                                   [&](const Participant &x) { return x.id == pid; });
            if (it == m_participants.end() && m_participants.size() < kMaxParticipants)
            {
                m_participants.push_back({pid, nick, host, owner});
            }
            if (host) m_hostParticipantId = pid;
        }
        else if (event == "leave")
        {
            m_participants.erase(
                std::remove_if(m_participants.begin(), m_participants.end(),
                               [&](const Participant &x) { return x.id == pid; }),
                m_participants.end());
            if (m_hostParticipantId == pid) m_hostParticipantId.clear();
        }
    }
    else if (kind == "error")
    {
        const auto e = j.value("error", nlohmann::json::object());
        const std::string code = e.value("code",    std::string{});
        const std::string text = e.value("message", std::string{});
        bool fatal = false;
        {
            std::lock_guard<std::mutex> lk(m_mu);
            m_lastError = code.empty() ? text : (code + ": " + text);
            // Hello-time rejections (password_wrong, password_required,
            // identity_in_use, bad_request) are followed by a server-
            // side close. IXWebSocket's auto-reconnect would then re-
            // open and resend the SAME bad hello forever. Treat any
            // error frame received before the welcome ack as fatal:
            // park the state in Error and disable reconnection so the
            // socket dies cleanly. The UI can then surface the error
            // and the user can correct the input and retry, which
            // builds a fresh WS via a new connectBySlug call.
            if (!m_helloAcked)
            {
                setStateLocked(State::Error);
                fatal = true;
                // Wipe the stale password so the next reconnect via
                // connectBySlug doesn't carry it forward by accident.
                if (code == "password_wrong" || code == "password_required")
                {
                    m_password.clear();
                }
            }
        }
        if (fatal && m_ws)
        {
            try { m_ws->disableAutomaticReconnection(); } catch (...) {}
        }
    }
    // pong is informational; ignore.
}

void ChatClient::appendMessage(Message m)
{
    std::lock_guard<std::mutex> lk(m_mu);
    if (!m_myParticipantId.empty() && m.participantId == m_myParticipantId)
    {
        m.local = true;
    }
    m_messages.push_back(std::move(m));
    while (m_messages.size() > kMaxMessages) m_messages.pop_front();
    m_unreadCount += 1;
}

void ChatClient::post(const std::string &body)
{
    if (body.empty()) return;

    bool canSend = false;
    {
        std::lock_guard<std::mutex> lk(m_mu);
        canSend = (m_state == State::Connected) && m_ws != nullptr && m_helloAcked;
    }
    if (!canSend) return;

    nlohmann::json frame = {
        {"kind", "post"},
        {"post", { {"body", body} }},
    };
    try
    {
        m_ws->sendText(frame.dump());
    }
    catch (const std::exception &e)
    {
        LOG_WARN(std::string("ChatClient: post failed: ") + e.what());
    }
}

void ChatClient::setNickname(const std::string &nick)
{
    std::string streamId;
    std::string slug;
    std::string currentNick;
    bool        asHost = false;
    {
        std::lock_guard<std::mutex> lk(m_mu);
        if (m_nickname == nick) return;
        m_nickname  = nick;
        streamId    = m_streamId;
        slug        = m_slug;
        currentNick = nick;
        asHost      = m_asHost;
    }
    // Reconnect to re-handshake — the wire protocol doesn't have a
    // mid-session rename frame. Preserve the host claim and the
    // target type (stream-linked vs standalone) across the reconnect.
    if (!slug.empty())
    {
        disconnect();
        connectBySlug(slug, currentNick);
    }
    else if (!streamId.empty())
    {
        disconnect();
        connect(streamId, currentNick, asHost);
    }
}

bool ChatClient::createStandaloneRoom(const std::string &title,
                                      const std::string &slug,
                                      const std::string &password,
                                      bool               listed,
                                      const std::string &ownerClientId,
                                      const std::string &ownerSecret,
                                      bool               isStreamRoom,
                                      std::string       &outRoomId,
                                      std::string       &outSlug,
                                      std::string       &outError)
{
    std::string baseUrl;
    {
        std::lock_guard<std::mutex> lk(m_mu);
        baseUrl = m_baseUrl;
    }
    if (baseUrl.empty())
    {
        outError = "no chat base URL configured";
        return false;
    }

    nlohmann::json body = nlohmann::json::object();
    if (!title.empty())         body["title"]            = title;
    if (!slug.empty())          body["slug"]             = slug;
    if (!password.empty())      body["password"]         = password;
    if (!ownerClientId.empty()) body["owner_client_id"]  = ownerClientId;
    if (!ownerSecret.empty())   body["owner_secret"]     = ownerSecret;
    body["listed"]         = listed;
    body["is_stream_room"] = isStreamRoom;

    const std::string url = deriveHttpFromWs(baseUrl) + "/rooms";
    auto resp = HttpClient::send(HttpClient::Method::POST, url, body.dump(), 5000);
    if (!resp.ok)
    {
        outError = resp.error.empty() ? "network failure" : resp.error;
        return false;
    }
    if (resp.statusCode != 200 && resp.statusCode != 201)
    {
        // Server returned a JSON error envelope; lift the message
        // when possible so the UI shows "slug already in use" rather
        // than "HTTP 409".
        std::string serverMsg;
        try
        {
            auto j = nlohmann::json::parse(resp.body);
            const auto err = j.value("error", nlohmann::json::object());
            serverMsg = err.value("message", std::string{});
        }
        catch (...) { /* swallow */ }
        outError = serverMsg.empty()
            ? ("HTTP " + std::to_string(resp.statusCode))
            : serverMsg;
        return false;
    }

    try
    {
        auto j = nlohmann::json::parse(resp.body);
        const auto data = j.value("data", nlohmann::json::object());
        outSlug   = data.value("slug",    std::string{});
        outRoomId = data.value("room_id", std::string{});
    }
    catch (const std::exception &e)
    {
        outError = std::string("parse: ") + e.what();
        return false;
    }
    if (outSlug.empty())
    {
        outError = "server returned no slug";
        return false;
    }
    return true;
}

bool ChatClient::deleteStandaloneRoom(const std::string &roomId,
                                      const std::string &ownerSecret,
                                      std::string       &outError)
{
    std::string baseUrl;
    {
        std::lock_guard<std::mutex> lk(m_mu);
        baseUrl = m_baseUrl;
    }
    if (baseUrl.empty())
    {
        outError = "no chat base URL configured";
        return false;
    }
    if (roomId.empty())
    {
        outError = "roomId required";
        return false;
    }
    if (ownerSecret.empty())
    {
        outError = "owner secret required";
        return false;
    }

    nlohmann::json body = nlohmann::json::object();
    body["owner_secret"] = ownerSecret;

    const std::string url = deriveHttpFromWs(baseUrl) + "/rooms/" + roomId;
    auto resp = HttpClient::send(HttpClient::Method::DELETE_, url, body.dump(), 5000);
    if (!resp.ok)
    {
        outError = resp.error.empty() ? "network failure" : resp.error;
        return false;
    }
    if (resp.statusCode != 200 && resp.statusCode != 204)
    {
        std::string serverMsg;
        try
        {
            auto j = nlohmann::json::parse(resp.body);
            const auto err = j.value("error", nlohmann::json::object());
            serverMsg = err.value("message", std::string{});
        }
        catch (...) { /* swallow */ }
        outError = serverMsg.empty()
            ? ("HTTP " + std::to_string(resp.statusCode))
            : serverMsg;
        return false;
    }
    return true;
}

bool ChatClient::roomExistsBySlug(const std::string &slug, std::string &outError)
{
    outError.clear();
    std::string baseUrl;
    {
        std::lock_guard<std::mutex> lk(m_mu);
        baseUrl = m_baseUrl;
    }
    if (baseUrl.empty() || slug.empty())
    {
        outError = "missing baseUrl or slug";
        return false;
    }
    const std::string url = deriveHttpFromWs(baseUrl) +
                            "/rooms/by-slug/" + slug;
    auto resp = HttpClient::send(HttpClient::Method::GET, url, "", 5000);
    if (!resp.ok)
    {
        outError = resp.error.empty() ? "network failure" : resp.error;
        return false;
    }
    if (resp.statusCode == 200) return true;
    if (resp.statusCode == 404) return false;
    outError = "HTTP " + std::to_string(resp.statusCode);
    return false;
}

bool ChatClient::setStandaloneRoomListed(const std::string &roomId,
                                         const std::string &ownerSecret,
                                         bool               listed,
                                         std::string       &outError)
{
    std::string baseUrl;
    {
        std::lock_guard<std::mutex> lk(m_mu);
        baseUrl = m_baseUrl;
    }
    if (baseUrl.empty() || roomId.empty() || ownerSecret.empty())
    {
        outError = "missing baseUrl, roomId or ownerSecret";
        return false;
    }
    nlohmann::json body = {
        {"owner_secret", ownerSecret},
        {"listed",       listed},
    };
    const std::string url = deriveHttpFromWs(baseUrl) + "/rooms/" + roomId;
    auto resp = HttpClient::send(HttpClient::Method::PATCH, url, body.dump(), 5000);
    if (!resp.ok)
    {
        outError = resp.error.empty() ? "network failure" : resp.error;
        return false;
    }
    if (resp.statusCode != 200)
    {
        std::string serverMsg;
        try
        {
            auto j = nlohmann::json::parse(resp.body);
            const auto err = j.value("error", nlohmann::json::object());
            serverMsg = err.value("message", std::string{});
        }
        catch (...) { /* swallow */ }
        outError = serverMsg.empty()
            ? ("HTTP " + std::to_string(resp.statusCode))
            : serverMsg;
        return false;
    }
    return true;
}

ChatClient::Snapshot ChatClient::getSnapshot() const
{
    std::lock_guard<std::mutex> lk(m_mu);
    Snapshot s;
    s.state             = m_state;
    s.lastError         = m_lastError;
    s.baseUrl           = m_baseUrl;
    s.streamId          = m_streamId;
    s.slug              = m_slug;
    s.roomId            = m_roomId;
    s.roomTitle         = m_roomTitle;
    s.ownerClientId     = m_ownerClientId;
    s.iAmOwner          = m_iAmOwner;
    s.nickname          = m_nickname;
    s.myParticipantId   = m_myParticipantId;
    s.hostParticipantId = m_hostParticipantId;
    s.iAmHost           = m_iAmHost;
    s.messages.assign(m_messages.begin(), m_messages.end());
    s.participants      = m_participants;
    s.unreadCount       = m_unreadCount;
    return s;
}

void ChatClient::markRead()
{
    std::lock_guard<std::mutex> lk(m_mu);
    m_unreadCount = 0;
}

bool ChatClient::isActive() const
{
    std::lock_guard<std::mutex> lk(m_mu);
    return m_state != State::Idle && m_state != State::Error;
}

void ChatClient::setStateLocked(State s)
{
    m_state = s;
}

void ChatClient::setErrorLocked(const std::string &err)
{
    m_lastError = err;
    m_state     = State::Error;
    LOG_WARN("ChatClient: " + err);
}

std::string ChatClient::httpBase() const
{
    std::lock_guard<std::mutex> lk(m_mu);
    return deriveHttpFromWs(m_baseUrl);
}
