#ifndef TCP_COMM_H
#define TCP_COMM_H

#include "parsecdb/comm/Comm.h"
#include "parsecdb/comm/item/TcpRequestWrapper.h"

#include <condition_variable>
#include <cstdint>
#include <exception>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace parsecdb {

class TcpComm : public Comm {
  private:
    // Messages from one sender with one tag. Receives take a ticket when they are posted and the reader thread numbers
    // messages as they arrive; ticket n consumes the n-th message. This matches posted receives to messages in posting
    // order, as MPI does, even when an asynchronous receive is completed after a later blocking one.
    struct Mailbox {
        uint64_t nextArrival{0};
        uint64_t nextTicket{0};
        std::map<uint64_t, std::vector<char>> messages;
    };

    int _rank{};
    int _size{3};
    int _basePort{18000};
    std::string _host{"127.0.0.1"};
    std::vector<std::string> _hosts; // --tcp_hosts=ip0,ip1,...: per-rank address (overrides _host)
    int _listenFd{-1};
    std::vector<int> _peerFds;
    std::vector<std::mutex> _sendMutexes;
    std::vector<std::thread> _readerThreads;
    std::mutex _messageMutex;
    std::condition_variable _messageCv;
    std::condition_variable _readerCv;
    int _activeReaders{0};
    bool _shuttingDown{false};
    std::exception_ptr _readerError;
    std::map<std::pair<int, int>, Mailbox> _mailboxes;

    // Secure transport on the server-server link (ranks 0 and 1), Conf::TCP_SECURE (--tcp_secure=off|auth|aead):
    //   auth: AES-128-GMAC over header, sequence number and payload (integrity, no confidentiality)
    //   aead: AES-128-GCM, payload encrypted, header and sequence number authenticated
    // Per-run directional keys come from an X25519 exchange authenticated with a pre-shared identity key
    // (Conf::TCP_IDENTITY_KEY, --tcp_identity_key=<file>, 32 bytes or 64 hex chars), HKDF-SHA256. The 96-bit
    // nonce is the per-direction message counter, and the receiver accepts only the next counter value
    // (anti-replay, anti-reorder).
    std::vector<void*> _sendCtx;  // EVP_CIPHER_CTX* per peer, used under _sendMutexes[peer]
    std::vector<void*> _recvCtx;  // EVP_CIPHER_CTX* per peer, used only by that peer's reader thread
    std::vector<uint64_t> _sendSeq;
    std::vector<uint64_t> _recvSeq;

  public:
    TcpComm();

    ~TcpComm() override;

    int rank_() override;

    void init_(int argc, char** argv) override;

    void finalize_() override;

    bool isServer_() override;

    bool isClient_() override;

    void send_(int64_t source, int width, int receiverRank, int tag) override;

    void send_(const std::vector<int64_t>& source, int width, int receiverRank, int tag) override;

    void send_(const std::string& source, int receiverRank, int tag) override;

    void receive_(int64_t& source, int width, int senderRank, int tag) override;

    void receive_(std::vector<int64_t>& source, int width, int senderRank, int tag) override;

    void receive_(std::string& target, int senderRank, int tag) override;

    TcpRequestWrapper* sendAsync_(const std::vector<int64_t>& source, int width, int receiverRank, int tag) override;

    TcpRequestWrapper* sendAsync_(const int64_t& source, int width, int receiverRank, int tag) override;

    TcpRequestWrapper* sendAsync_(const std::string& source, int receiverRank, int tag) override;

    TcpRequestWrapper* receiveAsync_(int64_t& target, int width, int senderRank, int tag) override;

    TcpRequestWrapper* receiveAsync_(std::vector<int64_t>& target, int count, int width, int senderRank,
                                     int tag) override;

    TcpRequestWrapper* receiveAsync_(std::string& target, int length, int senderRank, int tag) override;

  private:
    void parseConfig(int argc, char** argv);

    void establishConnections();

    bool securedPeer(int peer) const;

    void secureHandshake(int peer);

    void startReaderThreads();

    void readerLoop(int senderRank);

    int createListenSocket(int port);

    int connectToPeer(int peerRank);

    int acceptPeer();

    void closeFd(int& fd);

    void sendPayload(int receiverRank, int tag, const std::vector<char>& payload);

    std::vector<char> receivePayload(int senderRank, int tag);

    uint64_t reserveTicket(int senderRank, int tag);

    std::vector<char> takePayload(int senderRank, int tag, uint64_t ticket);

    bool readNextMessage(int senderRank, int& tag, std::vector<char>& payload);

    static void writeAll(int fd, const void* data, size_t length);

    static bool readAll(int fd, void* data, size_t length);

    static std::vector<char> encodeInt(int64_t value, int width);

    static std::vector<char> encodeVector(const std::vector<int64_t>& values, int width);

    static int64_t decodeInt(const std::vector<char>& payload, int width);

    static void decodeVector(const std::vector<char>& payload, int width, std::vector<int64_t>& target);

    static size_t elementSize(int width);
};

} // namespace parsecdb

#endif
