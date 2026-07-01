#include "core/net/UserspaceNetwork.h"

#include "core/net/DhcpServer.h"
#include "core/net/FrameBuilder.h"
#include "core/net/NetworkFlow.h"
#include "core/net/TcpNatConnection.h"
#include "core/net/VirtioNetHeader.h"
#include "platform/Logging.h"
#include "platform/net/HostSocket.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace tinyvmm {

namespace {

    constexpr std::uint16_t DhcpServerPort = 67;
    constexpr std::uint16_t DhcpClientPort = 68;

    constexpr std::size_t MaxTcpConnections = 4096;
    constexpr std::size_t MaxUdpBindings = 4096;
    constexpr std::size_t MaxIngestFrame = 65550; // Matches VirtioNet's MaxFrameSize.
    constexpr std::size_t MaxUdpPayload = 65507; // Largest UDP datagram payload.
    constexpr std::size_t RxSlotSize = ModernVirtioNetHeaderSize + MaxEthernetFrame;
    constexpr std::size_t RxSlotCount = 1024; // Receive backlog before frames are dropped.
    constexpr std::size_t TxQueueDepth = 2048; // Transmit backlog before frames are dropped.
    constexpr std::uint32_t InvalidSlot = 0xffffffffu;
    constexpr int ReactorTimeoutMilliseconds = 250;
    constexpr auto GcInterval = std::chrono::seconds(1);
    constexpr auto UdpIdleTimeout = std::chrono::seconds(60);
    constexpr auto TcpIdleTimeout = std::chrono::seconds(300);

    // A fixed-capacity FIFO of slot indices, so the receive path enqueues and
    // dequeues frames without ever allocating.
    class IndexRing {
    public:
        void initialise(std::size_t capacity) { m_buffer.assign(capacity + 1, 0); }
        [[nodiscard]] bool empty() const { return m_head == m_tail; }
        void push(std::uint32_t value)
        {
            m_buffer[m_tail] = value;
            m_tail = next(m_tail);
        }
        [[nodiscard]] std::uint32_t pop()
        {
            const std::uint32_t value = m_buffer[m_head];
            m_head = next(m_head);
            return value;
        }

    private:
        [[nodiscard]] std::size_t next(std::size_t index) const { return index + 1 == m_buffer.size() ? 0 : index + 1; }

        std::vector<std::uint32_t> m_buffer;
        std::size_t m_head { 0 };
        std::size_t m_tail { 0 };
    };

    // One receive frame: a virtio-net header followed by the Ethernet frame.
    struct RxSlot {
        std::array<std::uint8_t, RxSlotSize> bytes;
        std::size_t length { 0 };
    };

    // Preallocated pool of receive frames. The reactor thread reserves a free slot,
    // builds a frame straight into it, and commits it to `pending`; the guest's RX
    // thread scatters it out and recycles the slot. No per-frame allocation, and a
    // slot is only reserved by the single reactor thread at a time.
    struct ReceivePool {
        std::mutex mutex;
        std::condition_variable ready;
        std::vector<RxSlot> slots;
        std::vector<std::uint32_t> free;
        IndexRing pending;
        std::uint32_t reserved { InvalidSlot };

        void initialise(std::size_t count)
        {
            slots.resize(count);
            free.reserve(count);
            for (std::size_t i = 0; i < count; ++i)
                free.push_back(static_cast<std::uint32_t>(count - 1 - i));
            pending.initialise(count);
        }
    };

    struct UdpBinding {
        std::unique_ptr<HostDatagramSocket> socket;
        FlowKey key;
        std::chrono::steady_clock::time_point lastActivity;
    };

    // Which flow a host socket belongs to, so a reactor readiness event routes back
    // to the right binding or connection.
    struct SocketOwner {
        bool isTcp { false };
        FlowKey key;
    };

    class UserspaceNetwork final : public GuestFrameSink {
    public:
        UserspaceNetwork(const UserspaceNetworkConfig& config, std::uint16_t queueCount)
            : m_config(config)
            , m_dhcp(dhcpConfig(config))
            , m_reactor(createHostSocketReactor())
            , m_queueCount(queueCount == 0 ? 1 : queueCount)
            , m_nextInitialSequence(static_cast<std::uint32_t>(
                  std::chrono::steady_clock::now().time_since_epoch().count()))
        {
            m_name = "user " + config.guest.toString() + " gw " + config.gateway.toString();
            m_rx.initialise(RxSlotCount);
            m_txPending.reserve(TxQueueDepth);
            m_txDraining.reserve(TxQueueDepth);
            m_txFree.reserve(TxQueueDepth);
            m_thread = std::thread(&UserspaceNetwork::run, this);
        }

        ~UserspaceNetwork() override
        {
            m_stop.store(true, std::memory_order_release);
            m_reactor->wake();
            if (m_thread.joinable())
                m_thread.join();
            // Connections must be torn down before the reactor (their destructors
            // deregister their sockets), which the member order below guarantees.
            m_tcp.clear();
            for (auto& entry : m_udp)
                m_reactor->remove(entry.second.socket.get());
        }

        [[nodiscard]] std::string_view name() const { return m_name; }

        // ---- Front-end (NetworkBackend) entry points. ----

        [[nodiscard]] bool transmit(std::span<const std::uint8_t> frameWithVnetHeader)
        {
            if (frameWithVnetHeader.size() <= ModernVirtioNetHeaderSize)
                return true; // Nothing but a header; treat as accepted (dropped).
            std::vector<std::uint8_t> buffer = acquireTxBuffer();
            buffer.assign(frameWithVnetHeader.begin(), frameWithVnetHeader.end());
            return publishTxBuffer(std::move(buffer));
        }

        [[nodiscard]] bool transmitScatter(std::span<const NetSegment> segments)
        {
            std::vector<std::uint8_t> buffer = acquireTxBuffer();
            buffer.clear();
            for (const NetSegment& segment : segments) {
                if (buffer.size() + segment.size > MaxIngestFrame) {
                    recycleTxBuffer(std::move(buffer));
                    return false;
                }
                buffer.insert(buffer.end(), segment.data, segment.data + segment.size);
            }
            if (buffer.size() <= ModernVirtioNetHeaderSize) {
                recycleTxBuffer(std::move(buffer));
                return true; // Header-only frame; dropped.
            }
            return publishTxBuffer(std::move(buffer));
        }

        void waitReadable(std::uint16_t index, int timeoutMilliseconds)
        {
            if (index != 0) {
                // Receive is funnelled to queue 0; other queues never fill.
                std::this_thread::sleep_for(std::chrono::milliseconds(timeoutMilliseconds));
                return;
            }
            std::unique_lock lock(m_rx.mutex);
            if (m_rx.pending.empty())
                m_rx.ready.wait_for(lock, std::chrono::milliseconds(timeoutMilliseconds));
        }

        [[nodiscard]] std::size_t receiveCopy(std::uint16_t index, std::span<std::uint8_t> out)
        {
            const std::uint32_t slot = popReceiveSlot(index);
            if (slot == InvalidSlot)
                return 0;
            const RxSlot& frame = m_rx.slots[slot];
            const std::size_t n = std::min(frame.length, out.size());
            std::memcpy(out.data(), frame.bytes.data(), n);
            recycleReceiveSlot(slot);
            return n;
        }

        [[nodiscard]] std::size_t receiveScatter(std::uint16_t index, std::span<const NetSegment> segments)
        {
            const std::uint32_t slot = popReceiveSlot(index);
            if (slot == InvalidSlot)
                return 0;
            const RxSlot& frame = m_rx.slots[slot];
            std::size_t copied = 0;
            for (const NetSegment& segment : segments) {
                if (copied >= frame.length)
                    break;
                const std::size_t n = std::min(segment.size, frame.length - copied);
                std::memcpy(segment.data, frame.bytes.data() + copied, n);
                copied += n;
            }
            recycleReceiveSlot(slot);
            return copied;
        }

        // ---- GuestFrameSink: build a frame straight into a pooled receive slot. ----

        [[nodiscard]] std::span<std::uint8_t> reserveFrame() override
        {
            std::lock_guard lock(m_rx.mutex);
            if (m_rx.free.empty())
                return {};
            const std::uint32_t index = m_rx.free.back();
            m_rx.free.pop_back();
            m_rx.reserved = index;
            return std::span<std::uint8_t>(m_rx.slots[index].bytes).subspan(ModernVirtioNetHeaderSize, MaxEthernetFrame);
        }

        void commitFrame(std::size_t ethernetLength) override
        {
            const std::uint32_t index = m_rx.reserved;
            m_rx.reserved = InvalidSlot;
            if (ethernetLength == 0) {
                std::lock_guard lock(m_rx.mutex);
                m_rx.free.push_back(index);
                return;
            }
            RxSlot& slot = m_rx.slots[index];
            std::fill_n(slot.bytes.data(), ModernVirtioNetHeaderSize, std::uint8_t { 0 });
            slot.bytes[10] = 1; // num_buffers = 1 (single receive buffer).
            slot.length = ModernVirtioNetHeaderSize + ethernetLength;
            std::lock_guard lock(m_rx.mutex);
            m_rx.pending.push(index);
            m_rx.ready.notify_one();
        }

    private:
        [[nodiscard]] static DhcpConfig dhcpConfig(const UserspaceNetworkConfig& config)
        {
            return DhcpConfig {
                .serverIp = config.gateway,
                .offeredIp = config.guest,
                .netmask = config.netmask,
                .router = config.gateway,
                .dnsServer = config.dnsServer,
                .leaseSeconds = config.leaseSeconds,
            };
        }

        [[nodiscard]] std::uint32_t popReceiveSlot(std::uint16_t index)
        {
            if (index != 0)
                return InvalidSlot;
            std::lock_guard lock(m_rx.mutex);
            if (m_rx.pending.empty())
                return InvalidSlot;
            return m_rx.pending.pop();
        }

        void recycleReceiveSlot(std::uint32_t slot)
        {
            std::lock_guard lock(m_rx.mutex);
            m_rx.free.push_back(slot);
        }

        // ---- Transmit buffer pool. ----

        [[nodiscard]] std::vector<std::uint8_t> acquireTxBuffer()
        {
            std::lock_guard lock(m_txMutex);
            if (m_txFree.empty())
                return {}; // Grows the pool once during warmup, then reused.
            std::vector<std::uint8_t> buffer = std::move(m_txFree.back());
            m_txFree.pop_back();
            return buffer;
        }

        void recycleTxBuffer(std::vector<std::uint8_t>&& buffer)
        {
            std::lock_guard lock(m_txMutex);
            m_txFree.push_back(std::move(buffer));
        }

        [[nodiscard]] bool publishTxBuffer(std::vector<std::uint8_t>&& buffer)
        {
            std::lock_guard lock(m_txMutex);
            if (m_txPending.size() >= TxQueueDepth) {
                m_txFree.push_back(std::move(buffer));
                return false; // Transmit backlog full; drop like a real NIC.
            }
            m_txPending.push_back(std::move(buffer));
            m_reactor->wake();
            return true;
        }

        // ---- Reactor thread. ----

        void run()
        {
            std::array<HostSocketReadiness, 64> events;
            auto lastGc = std::chrono::steady_clock::now();
            while (!m_stop.load(std::memory_order_acquire)) {
                const std::size_t count = m_reactor->wait(events, ReactorTimeoutMilliseconds);
                drainGuestTx();
                for (std::size_t i = 0; i < count; ++i)
                    dispatchHostEvent(events[i]);

                const auto now = std::chrono::steady_clock::now();
                if (now - lastGc >= GcInterval) {
                    garbageCollect(now);
                    lastGc = now;
                }
            }
        }

        void drainGuestTx()
        {
            {
                std::lock_guard lock(m_txMutex);
                m_txDraining.swap(m_txPending); // O(1); m_txPending is now empty for producers.
            }
            for (std::vector<std::uint8_t>& buffer : m_txDraining) {
                if (buffer.size() > ModernVirtioNetHeaderSize)
                    processGuestFrame(std::span<const std::uint8_t>(buffer).subspan(ModernVirtioNetHeaderSize));
            }
            std::lock_guard lock(m_txMutex);
            for (std::vector<std::uint8_t>& buffer : m_txDraining)
                m_txFree.push_back(std::move(buffer));
            m_txDraining.clear();
        }

        void dispatchHostEvent(const HostSocketReadiness& readiness)
        {
            const auto owner = m_socketOwners.find(readiness.socket);
            if (owner == m_socketOwners.end())
                return;

            if (owner->second.isTcp) {
                const auto connection = m_tcp.find(owner->second.key);
                if (connection == m_tcp.end())
                    return;
                connection->second->onHostEvent(readiness.readable, readiness.writable, readiness.error);
                if (connection->second->finished())
                    reapTcp(connection);
            } else {
                const auto binding = m_udp.find(owner->second.key);
                if (binding != m_udp.end())
                    serviceUdp(binding->second);
            }
        }

        // ---- Inbound (guest -> host) processing. ----

        void processGuestFrame(std::span<const std::uint8_t> ethernetFrame)
        {
            const auto ethernet = EthernetHeader::parse(ethernetFrame);
            if (!ethernet)
                return;
            if (!ethernet->source.isMulticast() && !ethernet->source.isZero())
                m_guestMac = ethernet->source;

            const std::span<const std::uint8_t> payload = ethernetFrame.subspan(EthernetHeader::Size);
            if (ethernet->etherType == static_cast<std::uint16_t>(EtherType::Arp))
                handleArp(payload);
            else if (ethernet->etherType == static_cast<std::uint16_t>(EtherType::Ipv4))
                handleIpv4(payload);
        }

        void handleArp(std::span<const std::uint8_t> payload)
        {
            const auto arp = ArpPacket::parse(payload);
            if (!arp || arp->operation != static_cast<std::uint16_t>(ArpOperation::Request))
                return;
            if (!(arp->targetIp == m_config.gateway))
                return; // Proxy-ARP only the gateway; all off-link traffic routes through us.

            const std::span<std::uint8_t> frame = reserveFrame();
            if (frame.empty())
                return;
            const LinkEndpoints link { .destination = arp->senderMac, .source = m_config.gatewayMac };
            commitFrame(writeArpReply(frame, link, m_config.gatewayMac, m_config.gateway, arp->senderMac, arp->senderIp));
        }

        void handleIpv4(std::span<const std::uint8_t> packet)
        {
            const auto ip = Ipv4Header::parse(packet);
            if (!ip || ip->isFragmented())
                return;
            const std::size_t total = (ip->totalLength >= ip->headerLength && ip->totalLength <= packet.size())
                ? ip->totalLength
                : packet.size();
            if (total < ip->headerLength)
                return;
            const std::span<const std::uint8_t> transport = packet.subspan(ip->headerLength, total - ip->headerLength);

            switch (static_cast<IpProtocol>(ip->protocol)) {
            case IpProtocol::Udp:
                handleUdp(*ip, transport);
                break;
            case IpProtocol::Tcp:
                handleTcp(*ip, transport);
                break;
            case IpProtocol::Icmp:
                handleIcmp(*ip, transport);
                break;
            }
        }

        void handleUdp(const Ipv4Header& ip, std::span<const std::uint8_t> transport)
        {
            const auto udp = UdpHeader::parse(transport);
            if (!udp)
                return;
            const std::size_t declared = udp->length >= UdpHeader::Size ? udp->length - UdpHeader::Size : 0;
            const std::size_t available = transport.size() - UdpHeader::Size;
            const std::span<const std::uint8_t> payload = transport.subspan(UdpHeader::Size, std::min(declared, available));

            if (udp->destinationPort == DhcpServerPort) {
                handleDhcp(payload);
                return;
            }

            const FlowKey key { ip.source, udp->sourcePort, ip.destination, udp->destinationPort };
            UdpBinding* binding = findOrCreateUdp(key);
            if (!binding)
                return;
            binding->lastActivity = std::chrono::steady_clock::now();
            static_cast<void>(binding->socket->sendTo(payload, ip.destination.value, udp->destinationPort));
        }

        void handleDhcp(std::span<const std::uint8_t> payload)
        {
            const auto reply = m_dhcp.handle(payload);
            if (!reply || reply->size() > MaxUdpPayload)
                return;
            std::copy(reply->begin(), reply->end(), m_udpScratch.data() + UdpHeader::Size);
            deliverUdpDatagram(m_config.gateway, DhcpServerPort, Ipv4Address { 0xffffffffu }, DhcpClientPort, reply->size());
        }

        void handleTcp(const Ipv4Header& ip, std::span<const std::uint8_t> transport)
        {
            const auto tcp = TcpHeader::parse(transport);
            if (!tcp)
                return;
            const std::span<const std::uint8_t> payload = transport.subspan(std::min<std::size_t>(tcp->dataOffset, transport.size()));
            const FlowKey key { ip.source, tcp->sourcePort, ip.destination, tcp->destinationPort };

            const auto existing = m_tcp.find(key);
            if (existing != m_tcp.end()) {
                existing->second->onGuestSegment(*tcp, payload);
                if (existing->second->finished())
                    reapTcp(existing);
                return;
            }

            // A new flow must open with a bare SYN; anything else is stale.
            if (!tcp->hasFlag(TcpFlag::Syn) || tcp->hasFlag(TcpFlag::Ack) || m_tcp.size() >= MaxTcpConnections) {
                sendStrayTcpReset(ip, *tcp);
                return;
            }

            auto socket = m_reactor->createStreamSocket();
            HostStreamSocket* rawSocket = socket.get();
            const LinkEndpoints link { .destination = m_guestMac, .source = m_config.gatewayMac };
            auto connection = std::make_unique<TcpNatConnection>(
                *m_reactor, *this, link, key, std::move(socket), *tcp, nextInitialSequence());
            m_socketOwners.emplace(rawSocket, SocketOwner { true, key });
            const auto inserted = m_tcp.emplace(key, std::move(connection)).first;
            if (inserted->second->finished())
                reapTcp(inserted);
        }

        void handleIcmp(const Ipv4Header& ip, std::span<const std::uint8_t> transport)
        {
            const auto icmp = IcmpHeader::parse(transport);
            if (!icmp || icmp->type != static_cast<std::uint8_t>(IcmpType::EchoRequest))
                return;
            if (!(ip.destination == m_config.gateway))
                return; // Only the gateway answers pings; external ICMP is not proxied.

            const std::span<std::uint8_t> frame = reserveFrame();
            if (frame.empty())
                return;
            const std::span<const std::uint8_t> echoData = transport.subspan(IcmpHeader::Size);
            const LinkEndpoints link { .destination = m_guestMac, .source = m_config.gatewayMac };
            commitFrame(writeIcmpFrame(frame, link, m_config.gateway, ip.source,
                static_cast<std::uint8_t>(IcmpType::EchoReply), 0, icmp->identifier, icmp->sequence, echoData,
                m_ipIdentification++));
        }

        void sendStrayTcpReset(const Ipv4Header& ip, const TcpHeader& tcp)
        {
            const std::span<std::uint8_t> frame = reserveFrame();
            if (frame.empty())
                return;
            const LinkEndpoints link { .destination = m_guestMac, .source = m_config.gatewayMac };
            const std::uint32_t sequence = tcp.hasFlag(TcpFlag::Ack) ? tcp.acknowledgement : 0;
            commitFrame(writeTcpSegment(frame, link, ip.destination, tcp.destinationPort, ip.source, tcp.sourcePort,
                sequence, tcp.sequence + 1, TcpFlag::Rst | TcpFlag::Ack, 0, 0, m_ipIdentification++));
        }

        // ---- Outbound (host -> guest) UDP servicing. ----

        void serviceUdp(UdpBinding& binding)
        {
            while (true) {
                std::uint32_t sourceIp = 0;
                std::uint16_t sourcePort = 0;
                // Receive straight into the datagram scratch, leaving room for the
                // UDP header that deliverUdpDatagram stamps in front.
                const std::span<std::uint8_t> region { m_udpScratch.data() + UdpHeader::Size, MaxUdpPayload };
                const HostReceiveResult result = binding.socket->receiveFrom(region, sourceIp, sourcePort);
                if (result.status != HostReceiveStatus::Data)
                    break;
                binding.lastActivity = std::chrono::steady_clock::now();
                deliverUdpDatagram(binding.key.remoteIp, binding.key.remotePort, binding.key.guestIp,
                    binding.key.guestPort, result.size);
            }
        }

        // Stamps the UDP header over a payload already present at m_udpScratch +
        // UdpHeader::Size, then delivers it to the guest, IP-fragmenting when it
        // exceeds the MTU so a large host reply is never truncated.
        void deliverUdpDatagram(Ipv4Address sourceIp, std::uint16_t sourcePort, Ipv4Address destinationIp,
            std::uint16_t destinationPort, std::size_t payloadLength)
        {
            const std::span<std::uint8_t> datagram { m_udpScratch.data(), UdpHeader::Size + payloadLength };
            storeBe16(datagram, 0, sourcePort);
            storeBe16(datagram, 2, destinationPort);
            storeBe16(datagram, 4, static_cast<std::uint16_t>(datagram.size()));
            storeBe16(datagram, 6, 0);
            storeBe16(datagram, 6, transportChecksum(sourceIp, destinationIp, IpProtocol::Udp, datagram));
            deliverIpv4(sourceIp, destinationIp, IpProtocol::Udp, datagram);
        }

        void deliverIpv4(Ipv4Address sourceIp, Ipv4Address destinationIp, IpProtocol protocol, std::span<const std::uint8_t> transport)
        {
            constexpr std::size_t MaxIpPayload = 1480; // 1500-byte MTU minus the IPv4 header; a multiple of 8.
            const LinkEndpoints link { .destination = m_guestMac, .source = m_config.gatewayMac };
            const bool fragmented = transport.size() > MaxIpPayload;
            const std::uint16_t identification = m_ipIdentification++;
            for (std::size_t offset = 0; offset < transport.size() || offset == 0;) {
                const std::size_t remaining = transport.size() - offset;
                const bool last = remaining <= MaxIpPayload;
                const std::size_t chunk = last ? remaining : MaxIpPayload;
                const std::span<std::uint8_t> frame = reserveFrame();
                if (frame.empty())
                    return; // Backlog full; drop the (rest of the) datagram.
                commitFrame(writeIpv4Fragment(frame, link, sourceIp, destinationIp, protocol, identification,
                    static_cast<std::uint16_t>(offset), fragmented && !last, transport.subspan(offset, chunk)));
                offset += chunk;
                if (!fragmented)
                    break;
            }
        }

        [[nodiscard]] UdpBinding* findOrCreateUdp(const FlowKey& key)
        {
            const auto existing = m_udp.find(key);
            if (existing != m_udp.end())
                return &existing->second;
            if (m_udp.size() >= MaxUdpBindings)
                return nullptr;

            auto socket = m_reactor->createDatagramSocket();
            HostDatagramSocket* rawSocket = socket.get();
            m_reactor->add(rawSocket, true, false);
            m_socketOwners.emplace(rawSocket, SocketOwner { false, key });
            UdpBinding binding { std::move(socket), key, std::chrono::steady_clock::now() };
            return &m_udp.emplace(key, std::move(binding)).first->second;
        }

        // ---- Housekeeping. ----

        void reapTcp(std::unordered_map<FlowKey, std::unique_ptr<TcpNatConnection>, FlowKeyHash>::iterator it)
        {
            m_socketOwners.erase(it->second->socket());
            m_tcp.erase(it); // The connection's destructor deregisters its socket.
        }

        void reapUdp(std::unordered_map<FlowKey, UdpBinding, FlowKeyHash>::iterator it)
        {
            m_reactor->remove(it->second.socket.get());
            m_socketOwners.erase(it->second.socket.get());
            m_udp.erase(it);
        }

        void garbageCollect(std::chrono::steady_clock::time_point now)
        {
            for (auto it = m_udp.begin(); it != m_udp.end();) {
                if (now - it->second.lastActivity > UdpIdleTimeout) {
                    const auto stale = it++;
                    reapUdp(stale);
                } else {
                    ++it;
                }
            }
            for (auto it = m_tcp.begin(); it != m_tcp.end();) {
                if (it->second->finished() || now - it->second->lastActivity() > TcpIdleTimeout) {
                    const auto stale = it++;
                    reapTcp(stale);
                } else {
                    ++it;
                }
            }
        }

        [[nodiscard]] std::uint32_t nextInitialSequence()
        {
            m_nextInitialSequence += 0x0000fa00u;
            return m_nextInitialSequence;
        }

        UserspaceNetworkConfig m_config;
        DhcpServer m_dhcp;
        std::string m_name;
        MacAddress m_guestMac; // Learned from the first guest frame.

        // The reactor must outlive every flow, so it precedes the flow tables.
        std::unique_ptr<HostSocketReactor> m_reactor;
        std::unordered_map<HostSocket*, SocketOwner> m_socketOwners;
        std::unordered_map<FlowKey, UdpBinding, FlowKeyHash> m_udp;
        std::unordered_map<FlowKey, std::unique_ptr<TcpNatConnection>, FlowKeyHash> m_tcp;

        ReceivePool m_rx;
        std::uint16_t m_queueCount { 1 };

        std::mutex m_txMutex;
        std::vector<std::vector<std::uint8_t>> m_txPending; // Filled by vCPU threads.
        std::vector<std::vector<std::uint8_t>> m_txDraining; // Reactor's working batch.
        std::vector<std::vector<std::uint8_t>> m_txFree; // Recycled transmit buffers.

        // Scratch for assembling one outbound UDP datagram before fragmentation
        // (reused; host datagrams are received straight into it).
        std::array<std::uint8_t, UdpHeader::Size + MaxUdpPayload> m_udpScratch {};

        std::uint16_t m_ipIdentification { 0 };
        std::uint32_t m_nextInitialSequence { 0 };
        std::atomic_bool m_stop { false };
        std::thread m_thread;
    };

    // One virtio-net queue's view of the shared engine. Transmit funnels every
    // queue's frames into the engine; receive is delivered on queue 0.
    class UserspaceNetworkBackend final : public NetworkBackend {
    public:
        UserspaceNetworkBackend(std::shared_ptr<UserspaceNetwork> engine, std::uint16_t index)
            : m_engine(std::move(engine))
            , m_index(index)
        {
        }

        [[nodiscard]] std::string_view name() const override { return m_engine->name(); }
        [[nodiscard]] std::uint16_t virtioNetHeaderSize() const override { return ModernVirtioNetHeaderSize; }

        [[nodiscard]] std::size_t read(std::span<std::uint8_t> packet) override { return m_engine->receiveCopy(m_index, packet); }
        [[nodiscard]] bool write(std::span<const std::uint8_t> packet) override { return m_engine->transmit(packet); }
        void waitReadable(int timeoutMilliseconds) override { m_engine->waitReadable(m_index, timeoutMilliseconds); }
        [[nodiscard]] std::size_t readv(std::span<const NetSegment> segments) override { return m_engine->receiveScatter(m_index, segments); }
        [[nodiscard]] bool writev(std::span<const NetSegment> segments) override { return m_engine->transmitScatter(segments); }

    private:
        std::shared_ptr<UserspaceNetwork> m_engine;
        std::uint16_t m_index { 0 };
    };

} // namespace

std::vector<std::unique_ptr<NetworkBackend>> createUserspaceNetworkBackends(
    const UserspaceNetworkConfig& config, std::uint16_t queueCount)
{
    const std::uint16_t count = queueCount == 0 ? 1 : queueCount;
    auto engine = std::make_shared<UserspaceNetwork>(config, count);
    logInfo("virtio-net: userspace NAT {} dns {} ({} queue{})", engine->name(), config.dnsServer.toString(),
        count, count == 1 ? "" : "s");

    std::vector<std::unique_ptr<NetworkBackend>> backends;
    backends.reserve(count);
    for (std::uint16_t i = 0; i < count; ++i)
        backends.push_back(std::make_unique<UserspaceNetworkBackend>(engine, i));
    return backends;
}

} // namespace tinyvmm
