#include "parsecdb/comm/TcpComm.h"

#include "parsecdb/conf/AppConfig.h"
#include "parsecdb/conf/Conf.h"

#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <future>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdexcept>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include <fstream>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/kdf.h>
#include <openssl/crypto.h>

namespace parsecdb {

namespace {
struct MessageHeader {
    int32_t senderRank;
    int32_t tag;
    uint64_t payloadSize;
};

int64_t parseIntParam(const std::string& name, int64_t defaultValue) {
    if (!AppConfig::has(name)) {
        return defaultValue;
    }
    auto value = AppConfig::getString(name, "");
    try {
        return std::stoll(value);
    } catch (const std::exception& ex) {
        throw std::runtime_error("Invalid integer for " + name + ": " + value);
    }
}

std::string parseStringParam(const std::string& name, const std::string& defaultValue) {
    return AppConfig::getString(name, defaultValue);
}

#ifdef MSG_NOSIGNAL
constexpr int SEND_FLAGS = MSG_NOSIGNAL;
#else
constexpr int SEND_FLAGS = 0;
#endif

void configurePeerSocket(int fd) {
    int yes = 1;
    // MPC protocols exchange many small, latency-bound messages. Without TCP_NODELAY, Nagle's algorithm interacts
    // with delayed ACKs and stalls every round trip by tens of milliseconds.
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
#ifdef SO_NOSIGPIPE
    // Prevent a write to a peer that already closed from killing the process with SIGPIPE.
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &yes, sizeof(yes));
#endif
}

constexpr int64_t SHUTDOWN_TIMEOUT_MS = 30000;

std::runtime_error socketError(const std::string& message) {
    return std::runtime_error(message + ": " + std::strerror(errno));
}

constexpr size_t GCM_TAG = 16;
constexpr size_t KEY_LEN = 16;

void cryptoCheck(int ok, const char* what) {
    if (ok != 1) {
        throw std::runtime_error(std::string("secure transport: ") + what + " failed");
    }
}

std::vector<unsigned char> loadIdentityKey(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw std::runtime_error("cannot read tcp_identity_key " + path);
    }
    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<unsigned char> key;
    if (raw.size() == 32) {   // a raw key: taken as it is (it may end in bytes that look like whitespace)
        key.assign(raw.begin(), raw.end());
    } else {
        std::string hex = raw;
        while (!hex.empty() && (hex.back() == '\n' || hex.back() == '\r' || hex.back() == ' ')) {
            hex.pop_back();
        }
        if (hex.size() != 64 || hex.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) {
            OPENSSL_cleanse(raw.data(), raw.size());
            OPENSSL_cleanse(hex.data(), hex.size());
            throw std::runtime_error("tcp_identity_key must hold 32 bytes or 64 hex characters");
        }
        for (size_t i = 0; i < 64; i += 2) {
            key.push_back(static_cast<unsigned char>(std::stoi(hex.substr(i, 2), nullptr, 16)));
        }
        OPENSSL_cleanse(hex.data(), hex.size());
    }
    OPENSSL_cleanse(raw.data(), raw.size());
    return key;
}

std::vector<unsigned char> hmacSha256(const std::vector<unsigned char>& key, const std::vector<unsigned char>& msg) {
    std::vector<unsigned char> out(32);
    unsigned int len = 0;
    if (!HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()), msg.data(), msg.size(), out.data(), &len) ||
        len != 32) {
        throw std::runtime_error("secure transport: HMAC failed");
    }
    return out;
}

std::vector<unsigned char> hkdfSha256(const std::vector<unsigned char>& ikm, const std::vector<unsigned char>& salt,
                                      const std::string& info, size_t length) {
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, nullptr);
    std::vector<unsigned char> out(length);
    size_t outLen = length;
    bool ok = ctx && EVP_PKEY_derive_init(ctx) == 1 && EVP_PKEY_CTX_set_hkdf_md(ctx, EVP_sha256()) == 1 &&
              EVP_PKEY_CTX_set1_hkdf_salt(ctx, salt.data(), static_cast<int>(salt.size())) == 1 &&
              EVP_PKEY_CTX_set1_hkdf_key(ctx, ikm.data(), static_cast<int>(ikm.size())) == 1 &&
              EVP_PKEY_CTX_add1_hkdf_info(ctx, reinterpret_cast<const unsigned char*>(info.data()),
                                          static_cast<int>(info.size())) == 1 &&
              EVP_PKEY_derive(ctx, out.data(), &outLen) == 1 && outLen == length;
    EVP_PKEY_CTX_free(ctx);
    if (!ok) {
        throw std::runtime_error("secure transport: HKDF failed");
    }
    return out;
}

// 96-bit GCM nonce: 4 zero bytes then the 64-bit message counter (big endian). Keys are per direction, so a
// (key, nonce) pair never repeats within a run.
void makeNonce(uint64_t seq, unsigned char nonce[12]) {
    std::memset(nonce, 0, 4);
    for (int i = 0; i < 8; ++i) {
        nonce[11 - i] = static_cast<unsigned char>(seq >> (8 * i));
    }
}
} // namespace

TcpComm::TcpComm() : _peerFds(3, -1), _sendMutexes(3), _readerThreads(3) {}

TcpComm::~TcpComm() { finalize_(); }

int TcpComm::rank_() { return _rank; }

void TcpComm::init_(int argc, char** argv) {
    parseConfig(argc, argv);
    if (_size != 3) {
        throw std::runtime_error("3 parties restricted.");
    }
    _peerFds.assign(_size, -1);
    _sendMutexes = std::vector<std::mutex>(_size);
    _readerThreads = std::vector<std::thread>(_size);
    _sendCtx.assign(_size, nullptr);
    _recvCtx.assign(_size, nullptr);
    _sendSeq.assign(_size, 0);
    _recvSeq.assign(_size, 0);
    establishConnections();
    for (int peer = 0; peer < _size; ++peer) {
        if (securedPeer(peer)) {
            secureHandshake(peer);
        }
    }
    startReaderThreads();
}

void TcpComm::finalize_() {
    {
        std::lock_guard<std::mutex> lock(_messageMutex);
        if (_shuttingDown) {
            return;
        }
        _shuttingDown = true;
    }
    _messageCv.notify_all();

    closeFd(_listenFd);

    // Graceful close: half-close the write side so every peer observes EOF only after all data we sent, then wait
    // for each peer to do the same. close() alone does not wake a thread blocked in recv() on Linux, which made
    // finalize hang forever while joining the reader threads.
    for (int peer = 0; peer < static_cast<int>(_peerFds.size()); ++peer) {
        if (_peerFds[peer] >= 0) {
            std::lock_guard<std::mutex> sendLock(_sendMutexes[peer]);
            ::shutdown(_peerFds[peer], SHUT_WR);
        }
    }

    {
        std::unique_lock<std::mutex> lock(_messageMutex);
        bool drained = _readerCv.wait_for(lock, std::chrono::milliseconds(SHUTDOWN_TIMEOUT_MS),
                                          [this]() { return _activeReaders == 0; });
        if (!drained) {
            // A peer did not close its side in time (crashed or never finalized). Force blocked readers to return.
            for (int fd : _peerFds) {
                if (fd >= 0) {
                    ::shutdown(fd, SHUT_RDWR);
                }
            }
        }
    }

    for (auto& reader : _readerThreads) {
        if (reader.joinable()) {
            reader.join();
        }
    }
    for (auto& fd : _peerFds) {
        closeFd(fd);
    }
    for (auto* ctx : _sendCtx) {
        EVP_CIPHER_CTX_free(static_cast<EVP_CIPHER_CTX*>(ctx));
    }
    for (auto* ctx : _recvCtx) {
        EVP_CIPHER_CTX_free(static_cast<EVP_CIPHER_CTX*>(ctx));
    }
    _sendCtx.clear();
    _recvCtx.clear();
}

bool TcpComm::isServer_() { return _rank == 0 || _rank == 1; }

bool TcpComm::isClient_() { return !isServer_(); }

void TcpComm::send_(int64_t source, int width, int receiverRank, int tag) {
    sendPayload(receiverRank, tag, encodeInt(source, width));
}

void TcpComm::send_(const std::vector<int64_t>& source, int width, int receiverRank, int tag) {
    sendPayload(receiverRank, tag, encodeVector(source, width));
}

void TcpComm::send_(const std::string& source, int receiverRank, int tag) {
    sendPayload(receiverRank, tag, std::vector<char>(source.begin(), source.end()));
}

void TcpComm::receive_(int64_t& source, int width, int senderRank, int tag) {
    source = decodeInt(receivePayload(senderRank, tag), width);
}

void TcpComm::receive_(std::vector<int64_t>& source, int width, int senderRank, int tag) {
    decodeVector(receivePayload(senderRank, tag), width, source);
}

void TcpComm::receive_(std::string& target, int senderRank, int tag) {
    auto payload = receivePayload(senderRank, tag);
    target.assign(payload.begin(), payload.end());
}

// Asynchronous operations do not start a thread per message. A send completes immediately: the peer's reader thread
// drains its socket continuously, so a blocking write cannot deadlock. A receive reserves its place in the message
// order now and takes the message when it is waited on.
template <typename Send> static TcpRequestWrapper* completedSend(Send send) {
    std::promise<void> done;
    try {
        send();
        done.set_value();
    } catch (...) {
        done.set_exception(std::current_exception());
    }
    return new TcpRequestWrapper(done.get_future());
}

TcpRequestWrapper* TcpComm::sendAsync_(const std::vector<int64_t>& source, int width, int receiverRank, int tag) {
    return completedSend([&]() { send_(source, width, receiverRank, tag); });
}

TcpRequestWrapper* TcpComm::sendAsync_(const int64_t& source, int width, int receiverRank, int tag) {
    return completedSend([&]() { send_(source, width, receiverRank, tag); });
}

TcpRequestWrapper* TcpComm::sendAsync_(const std::string& source, int receiverRank, int tag) {
    return completedSend([&]() { send_(source, receiverRank, tag); });
}

TcpRequestWrapper* TcpComm::receiveAsync_(int64_t& target, int width, int senderRank, int tag) {
    uint64_t ticket = reserveTicket(senderRank, tag);
    return new TcpRequestWrapper(std::async(std::launch::deferred, [this, &target, width, senderRank, tag, ticket]() {
        target = decodeInt(takePayload(senderRank, tag, ticket), width);
    }));
}

TcpRequestWrapper* TcpComm::receiveAsync_(std::vector<int64_t>& target, int count, int width, int senderRank, int tag) {
    uint64_t ticket = reserveTicket(senderRank, tag);
    return new TcpRequestWrapper(
        std::async(std::launch::deferred, [this, &target, count, width, senderRank, tag, ticket]() {
            decodeVector(takePayload(senderRank, tag, ticket), width, target);
            if (count >= 0 && static_cast<int>(target.size()) > count) {
                target.resize(count);
            }
        }));
}

TcpRequestWrapper* TcpComm::receiveAsync_(std::string& target, int length, int senderRank, int tag) {
    uint64_t ticket = reserveTicket(senderRank, tag);
    return new TcpRequestWrapper(std::async(std::launch::deferred, [this, &target, length, senderRank, tag, ticket]() {
        auto payload = takePayload(senderRank, tag, ticket);
        target.assign(payload.begin(), payload.end());
        if (length >= 0 && static_cast<int>(target.size()) > length) {
            target.resize(length);
        }
    }));
}

void TcpComm::parseConfig(int argc, char** argv) {
    (void)argc;
    (void)argv;
    _rank = static_cast<int>(parseIntParam("tcp_rank", 0));
    _size = static_cast<int>(parseIntParam("tcp_size", 3));
    _basePort = static_cast<int>(parseIntParam("tcp_base_port", 18000));
    _host = parseStringParam("tcp_host", "127.0.0.1");
    // ranks on several machines: --tcp_hosts=<addr of rank 0>,<addr of rank 1>,...
    const std::string hosts = parseStringParam("tcp_hosts", "");
    for (size_t pos = 0; !hosts.empty() && pos <= hosts.size();) {
        const size_t comma = hosts.find(',', pos);
        const size_t end = comma == std::string::npos ? hosts.size() : comma;
        _hosts.push_back(hosts.substr(pos, end - pos));
        pos = end + 1;
    }
    if (!_hosts.empty() && static_cast<int>(_hosts.size()) != _size) {
        throw std::runtime_error("tcp_hosts must list one address per rank.");
    }

    if (_rank < 0 || _rank >= _size) {
        throw std::runtime_error("tcp_rank must be in [0, tcp_size).");
    }

    // Conf::init only reports a bad value; never fall back to a plain link because of a typo
    if (AppConfig::has("tcp_secure") && parseStringParam("tcp_secure", "") != "off" &&
        Conf::TCP_SECURE == Conf::TCP_SECURE_OFF) {
        throw std::runtime_error("tcp_secure must be off, auth or aead.");
    }
    if (Conf::TCP_SECURE != Conf::TCP_SECURE_OFF && isServer_() && Conf::TCP_IDENTITY_KEY.empty()) {
        throw std::runtime_error("tcp_secure needs tcp_identity_key on the servers.");
    }
}

bool TcpComm::securedPeer(int peer) const {
    // only the server-server link: the client exists to feed inputs and check results
    return Conf::TCP_SECURE != Conf::TCP_SECURE_OFF && (_rank == 0 || _rank == 1) && (peer == 0 || peer == 1) && peer != _rank;
}

void TcpComm::secureHandshake(int peer) {
    const int fd = _peerFds[peer];
    auto identity = loadIdentityKey(Conf::TCP_IDENTITY_KEY);

    // ephemeral X25519 key for this run
    EVP_PKEY* mine = nullptr;
    EVP_PKEY_CTX* kctx = EVP_PKEY_CTX_new_id(EVP_PKEY_X25519, nullptr);
    cryptoCheck(kctx != nullptr && EVP_PKEY_keygen_init(kctx) == 1 && EVP_PKEY_keygen(kctx, &mine) == 1, "keygen");
    EVP_PKEY_CTX_free(kctx);
    unsigned char myPub[32];
    size_t pubLen = sizeof(myPub);
    cryptoCheck(EVP_PKEY_get_raw_public_key(mine, myPub, &pubLen) == 1 && pubLen == 32, "public key");

    unsigned char peerPub[32];
    writeAll(fd, myPub, sizeof(myPub));
    if (!readAll(fd, peerPub, sizeof(peerPub))) {
        throw std::runtime_error("secure transport: peer closed during handshake");
    }

    // transcript = "parsec-tcp-v1" | pub of rank 0 | pub of rank 1; each side proves the identity key over it
    const unsigned char* pub0 = _rank == 0 ? myPub : peerPub;
    const unsigned char* pub1 = _rank == 0 ? peerPub : myPub;
    std::vector<unsigned char> transcript;
    const std::string label = "parsec-tcp-v1";
    transcript.insert(transcript.end(), label.begin(), label.end());
    transcript.insert(transcript.end(), pub0, pub0 + 32);
    transcript.insert(transcript.end(), pub1, pub1 + 32);
    auto proof = [&](int who) {
        auto m = transcript;
        m.push_back(static_cast<unsigned char>(who));
        return hmacSha256(identity, m);
    };
    auto myProof = proof(_rank);
    unsigned char peerProof[32];
    writeAll(fd, myProof.data(), myProof.size());
    if (!readAll(fd, peerProof, sizeof(peerProof))) {
        throw std::runtime_error("secure transport: peer closed during handshake");
    }
    auto expected = proof(peer);
    if (CRYPTO_memcmp(expected.data(), peerProof, 32) != 0) {
        throw std::runtime_error("secure transport: peer failed identity check");
    }

    EVP_PKEY* theirs = EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, nullptr, peerPub, 32);
    EVP_PKEY_CTX* dctx = EVP_PKEY_CTX_new(mine, nullptr);
    std::vector<unsigned char> shared(32);
    size_t sharedLen = shared.size();
    cryptoCheck(theirs != nullptr && dctx != nullptr && EVP_PKEY_derive_init(dctx) == 1 &&
                    EVP_PKEY_derive_set_peer(dctx, theirs) == 1 &&
                    EVP_PKEY_derive(dctx, shared.data(), &sharedLen) == 1 && sharedLen == 32,
                "X25519");
    EVP_PKEY_CTX_free(dctx);
    EVP_PKEY_free(theirs);
    EVP_PKEY_free(mine);

    // salt binds the keys to the authenticated transcript
    auto salt = hmacSha256(identity, transcript);
    auto k01 = hkdfSha256(shared, salt, "parsec-tcp-v1 0->1", KEY_LEN);
    auto k10 = hkdfSha256(shared, salt, "parsec-tcp-v1 1->0", KEY_LEN);
    OPENSSL_cleanse(shared.data(), shared.size());
    OPENSSL_cleanse(identity.data(), identity.size());
    const auto& sendKey = _rank == 0 ? k01 : k10;
    const auto& recvKey = _rank == 0 ? k10 : k01;

    auto* sctx = EVP_CIPHER_CTX_new();
    auto* rctx = EVP_CIPHER_CTX_new();
    cryptoCheck(sctx && EVP_EncryptInit_ex(sctx, EVP_aes_128_gcm(), nullptr, sendKey.data(), nullptr), "send ctx");
    cryptoCheck(rctx && EVP_DecryptInit_ex(rctx, EVP_aes_128_gcm(), nullptr, recvKey.data(), nullptr), "recv ctx");
    _sendCtx[peer] = sctx;
    _recvCtx[peer] = rctx;
    OPENSSL_cleanse(k01.data(), k01.size());
    OPENSSL_cleanse(k10.data(), k10.size());
}

void TcpComm::establishConnections() {
    _listenFd = createListenSocket(_basePort + _rank);

    for (int peer = 0; peer < _rank; ++peer) {
        _peerFds[peer] = connectToPeer(peer);
    }

    for (int peer = _rank + 1; peer < _size; ++peer) {
        int fd = acceptPeer();
        int32_t peerRank = -1;
        readAll(fd, &peerRank, sizeof(peerRank));
        if (peerRank < 0 || peerRank >= _size || peerRank <= _rank) {
            close(fd);
            throw std::runtime_error("Invalid TCP peer rank.");
        }
        _peerFds[peerRank] = fd;
    }
}

void TcpComm::startReaderThreads() {
    for (int peer = 0; peer < _size; ++peer) {
        if (peer == _rank || _peerFds[peer] < 0) {
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(_messageMutex);
            ++_activeReaders;
        }
        _readerThreads[peer] = std::thread([this, peer]() { readerLoop(peer); });
    }
}

void TcpComm::readerLoop(int senderRank) {
    try {
        // Keep reading until the peer closes its write side, even while shutting down, so that the peer's final
        // messages are consumed and the connection closes cleanly instead of being reset.
        while (true) {
            int tag = 0;
            std::vector<char> payload;
            if (!readNextMessage(senderRank, tag, payload)) {
                break;
            }

            {
                std::lock_guard<std::mutex> lock(_messageMutex);
                auto& mailbox = _mailboxes[std::make_pair(senderRank, tag)];
                mailbox.messages.emplace(mailbox.nextArrival++, std::move(payload));
            }
            _messageCv.notify_all();
        }
    } catch (...) {
        std::lock_guard<std::mutex> lock(_messageMutex);
        if (!_shuttingDown && !_readerError) {
            _readerError = std::current_exception();
        }
    }
    {
        std::lock_guard<std::mutex> lock(_messageMutex);
        --_activeReaders;
    }
    _readerCv.notify_all();
    _messageCv.notify_all();
}

int TcpComm::createListenSocket(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        throw socketError("socket failed");
    }

    int yes = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) < 0) {
        close(fd);
        throw socketError("setsockopt failed");
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<uint16_t>(port));

    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        close(fd);
        throw socketError("bind failed");
    }

    if (listen(fd, _size) < 0) {
        close(fd);
        throw socketError("listen failed");
    }

    return fd;
}

int TcpComm::connectToPeer(int peerRank) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(_basePort + peerRank));
    const std::string& host = _hosts.empty() ? _host : _hosts[peerRank];
    if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
        throw std::runtime_error("tcp_host must be an IPv4 address.");
    }

    while (true) {
        // Use a fresh socket for every attempt: after a failed connect() the socket state is unspecified, and BSD
        // and macOS reject a second connect() on it with EINVAL.
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            throw socketError("socket failed");
        }
        if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
            configurePeerSocket(fd);
            int32_t rank = _rank;
            writeAll(fd, &rank, sizeof(rank));
            return fd;
        }
        int connectErrno = errno;
        close(fd);
        if (connectErrno != ECONNREFUSED && connectErrno != ENOENT && connectErrno != EINTR) {
            errno = connectErrno;
            throw socketError("connect failed");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

int TcpComm::acceptPeer() {
    int fd = accept(_listenFd, nullptr, nullptr);
    if (fd < 0) {
        throw socketError("accept failed");
    }
    configurePeerSocket(fd);
    return fd;
}

void TcpComm::closeFd(int& fd) {
    if (fd >= 0) {
        close(fd);
        fd = -1;
    }
}

void TcpComm::sendPayload(int receiverRank, int tag, const std::vector<char>& payload) {
    if (receiverRank < 0 || receiverRank >= _size || receiverRank == _rank) {
        throw std::runtime_error("Invalid receiver rank.");
    }

    MessageHeader header{static_cast<int32_t>(_rank), static_cast<int32_t>(tag), static_cast<uint64_t>(payload.size())};
    auto* ctx = static_cast<EVP_CIPHER_CTX*>(_sendCtx.empty() ? nullptr : _sendCtx[receiverRank]);

    // Send header and payload in one write so a message is never split across two TCP segments by the caller.
    std::vector<char> frame(sizeof(header) + payload.size() + (ctx ? GCM_TAG : 0));
    std::memcpy(frame.data(), &header, sizeof(header));

    std::lock_guard<std::mutex> lock(_sendMutexes[receiverRank]);
    if (ctx) {
        // the counter is taken under the send mutex, so wire order equals counter order
        const uint64_t seq = _sendSeq[receiverRank]++;
        unsigned char nonce[12];
        makeNonce(seq, nonce);
        int len = 0;
        cryptoCheck(EVP_EncryptInit_ex(ctx, nullptr, nullptr, nullptr, nonce), "nonce");
        cryptoCheck(EVP_EncryptUpdate(ctx, nullptr, &len, reinterpret_cast<const unsigned char*>(&header),
                                      sizeof(header)),
                    "aad");
        auto* body = reinterpret_cast<unsigned char*>(frame.data() + sizeof(header));
        const auto* plain = reinterpret_cast<const unsigned char*>(payload.data());
        if (!payload.empty()) {
            if (Conf::TCP_SECURE == Conf::TCP_SECURE_AEAD) {
                cryptoCheck(EVP_EncryptUpdate(ctx, body, &len, plain, static_cast<int>(payload.size())), "encrypt");
            } else {
                std::memcpy(body, plain, payload.size());
                cryptoCheck(EVP_EncryptUpdate(ctx, nullptr, &len, plain, static_cast<int>(payload.size())), "gmac");
            }
        }
        cryptoCheck(EVP_EncryptFinal_ex(ctx, body + payload.size(), &len), "final");
        cryptoCheck(EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, GCM_TAG, body + payload.size()), "tag");
    } else if (!payload.empty()) {
        std::memcpy(frame.data() + sizeof(header), payload.data(), payload.size());
    }
    writeAll(_peerFds[receiverRank], frame.data(), frame.size());
}

std::vector<char> TcpComm::receivePayload(int senderRank, int tag) {
    return takePayload(senderRank, tag, reserveTicket(senderRank, tag));
}

uint64_t TcpComm::reserveTicket(int senderRank, int tag) {
    if (senderRank < 0 || senderRank >= _size || senderRank == _rank) {
        throw std::runtime_error("Invalid sender rank.");
    }
    std::lock_guard<std::mutex> lock(_messageMutex);
    return _mailboxes[std::make_pair(senderRank, tag)].nextTicket++;
}

std::vector<char> TcpComm::takePayload(int senderRank, int tag, uint64_t ticket) {
    auto key = std::make_pair(senderRank, tag);
    std::unique_lock<std::mutex> lock(_messageMutex);
    // The reserved ticket keeps the mailbox alive until this receive has taken its message.
    auto& mailbox = _mailboxes[key];
    _messageCv.wait(lock, [this, &mailbox, ticket]() {
        return mailbox.messages.count(ticket) != 0 || _readerError || _shuttingDown;
    });

    auto it = mailbox.messages.find(ticket);
    if (it != mailbox.messages.end()) {
        auto payload = std::move(it->second);
        mailbox.messages.erase(it);
        if (mailbox.messages.empty() && mailbox.nextTicket == mailbox.nextArrival) {
            _mailboxes.erase(key);
        }
        return payload;
    }

    if (_readerError) {
        std::rethrow_exception(_readerError);
    }
    throw std::runtime_error("TCP receive interrupted.");
}

bool TcpComm::readNextMessage(int senderRank, int& tag, std::vector<char>& payload) {
    MessageHeader header{};
    if (!readAll(_peerFds[senderRank], &header, sizeof(header))) {
        return false;
    }
    if (header.senderRank != senderRank) {
        throw std::runtime_error("Unexpected TCP sender rank.");
    }
    tag = header.tag;

    auto* ctx = static_cast<EVP_CIPHER_CTX*>(_recvCtx.empty() ? nullptr : _recvCtx[senderRank]);
    payload.resize(header.payloadSize + (ctx ? GCM_TAG : 0));
    if (!payload.empty()) {
        if (!readAll(_peerFds[senderRank], payload.data(), payload.size())) {
            return false;
        }
    }
    if (ctx) {
        // only the next counter value is accepted: a replayed, dropped or reordered frame fails the tag check
        const uint64_t seq = _recvSeq[senderRank]++;
        unsigned char nonce[12];
        makeNonce(seq, nonce);
        auto* body = reinterpret_cast<unsigned char*>(payload.data());
        const size_t n = header.payloadSize;
        int len = 0;
        cryptoCheck(EVP_DecryptInit_ex(ctx, nullptr, nullptr, nullptr, nonce), "nonce");
        cryptoCheck(EVP_DecryptUpdate(ctx, nullptr, &len, reinterpret_cast<const unsigned char*>(&header),
                                      sizeof(header)),
                    "aad");
        if (n > 0) {
            if (Conf::TCP_SECURE == Conf::TCP_SECURE_AEAD) {
                cryptoCheck(EVP_DecryptUpdate(ctx, body, &len, body, static_cast<int>(n)), "decrypt");
            } else {
                cryptoCheck(EVP_DecryptUpdate(ctx, nullptr, &len, body, static_cast<int>(n)), "gmac");
            }
        }
        cryptoCheck(EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, GCM_TAG, body + n), "tag");
        if (EVP_DecryptFinal_ex(ctx, body + n, &len) != 1) {
            throw std::runtime_error("secure transport: message from rank " + std::to_string(senderRank) +
                                     " failed authentication (seq " + std::to_string(seq) + ")");
        }
        payload.resize(n);
    }
    return true;
}

void TcpComm::writeAll(int fd, const void* data, size_t length) {
    auto* cursor = static_cast<const char*>(data);
    while (length > 0) {
        ssize_t written = ::send(fd, cursor, length, SEND_FLAGS);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw socketError("send failed");
        }
        if (written == 0) {
            throw std::runtime_error("socket closed while sending");
        }
        cursor += written;
        length -= static_cast<size_t>(written);
    }
}

bool TcpComm::readAll(int fd, void* data, size_t length) {
    auto* cursor = static_cast<char*>(data);
    while (length > 0) {
        ssize_t received = recv(fd, cursor, length, 0);
        if (received < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw socketError("recv failed");
        }
        if (received == 0) {
            return false;
        }
        cursor += received;
        length -= static_cast<size_t>(received);
    }
    return true;
}

std::vector<char> TcpComm::encodeInt(int64_t value, int width) {
    if (!Conf::ENABLE_TRANSFER_COMPRESSION || width > 32) {
        std::vector<char> payload(sizeof(int64_t));
        auto converted = static_cast<int64_t>(value);
        std::memcpy(payload.data(), &converted, sizeof(converted));
        return payload;
    }
    std::vector<char> payload(elementSize(width));
    if (width == 1) {
        bool converted = static_cast<bool>(value);
        std::memcpy(payload.data(), &converted, sizeof(converted));
    } else if (width <= 8) {
        auto converted = static_cast<int8_t>(value);
        std::memcpy(payload.data(), &converted, sizeof(converted));
    } else if (width <= 16) {
        auto converted = static_cast<int16_t>(value);
        std::memcpy(payload.data(), &converted, sizeof(converted));
    } else {
        auto converted = static_cast<int32_t>(value);
        std::memcpy(payload.data(), &converted, sizeof(converted));
    }
    return payload;
}

std::vector<char> TcpComm::encodeVector(const std::vector<int64_t>& values, int width) {
    size_t itemSize = (!Conf::ENABLE_TRANSFER_COMPRESSION || width > 32) ? sizeof(int64_t) : elementSize(width);
    std::vector<char> payload(values.size() * itemSize);
    char* cursor = payload.data();
    for (auto value : values) {
        auto one = encodeInt(value, width);
        std::memcpy(cursor, one.data(), itemSize);
        cursor += itemSize;
    }
    return payload;
}

int64_t TcpComm::decodeInt(const std::vector<char>& payload, int width) {
    if (!Conf::ENABLE_TRANSFER_COMPRESSION || width > 32) {
        int64_t value = 0;
        std::memcpy(&value, payload.data(), sizeof(value));
        return value;
    }
    if (width == 1) {
        bool value = false;
        std::memcpy(&value, payload.data(), sizeof(value));
        return value;
    }
    if (width <= 8) {
        int8_t value = 0;
        std::memcpy(&value, payload.data(), sizeof(value));
        return value;
    }
    if (width <= 16) {
        int16_t value = 0;
        std::memcpy(&value, payload.data(), sizeof(value));
        return value;
    }
    int32_t value = 0;
    std::memcpy(&value, payload.data(), sizeof(value));
    return value;
}

void TcpComm::decodeVector(const std::vector<char>& payload, int width, std::vector<int64_t>& target) {
    size_t itemSize = (!Conf::ENABLE_TRANSFER_COMPRESSION || width > 32) ? sizeof(int64_t) : elementSize(width);
    if (itemSize == 0 || payload.size() % itemSize != 0) {
        throw std::runtime_error("Invalid TCP vector payload size.");
    }

    target.resize(payload.size() / itemSize);
    for (size_t i = 0; i < target.size(); ++i) {
        std::vector<char> one(itemSize);
        std::memcpy(one.data(), payload.data() + i * itemSize, itemSize);
        target[i] = decodeInt(one, width);
    }
}

size_t TcpComm::elementSize(int width) {
    if (width == 1) {
        return sizeof(bool);
    }
    if (width <= 8) {
        return sizeof(int8_t);
    }
    if (width <= 16) {
        return sizeof(int16_t);
    }
    if (width <= 32) {
        return sizeof(int32_t);
    }
    return sizeof(int64_t);
}

} // namespace parsecdb
