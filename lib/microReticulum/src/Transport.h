// microReticulum, by Chad Attermann, Apache-2.0 (lib/microReticulum/LICENSE).
// Changed for RTNode (https://github.com/jrl290/RTNode-HeltecV4); the changes
// are in RTNode's git history.

#pragma once

#include "Packet.h"
#include "Bytes.h"
#include "Type.h"

#include <map>
#include <vector>
#include <deque>
#include <list>
#include <set>
#include <array>
#include <memory>
#include <functional>
#include <stdint.h>

//#define INTERFACES_SET
//#define INTERFACES_LIST
#define INTERFACES_MAP

//#define DESTINATIONS_SET
#define DESTINATIONS_MAP

namespace RNS {

	class Reticulum;
	class Identity;
	class Destination;
	class Interface;
	class Link;
	class Packet;
	class PacketReceipt;

	class AnnounceHandler {
	public:
		// The initialisation method takes the optional
		// aspect_filter argument. If aspect_filter is set to
		// None, all announces will be passed to the instance.
		// If only some announces are wanted, it can be set to
		// an aspect string.
		AnnounceHandler(const char* aspect_filter = nullptr) { if (aspect_filter != nullptr) _aspect_filter = aspect_filter; }
		// This method will be called by Reticulums Transport
		// system when an announce arrives that matches the
		// configured aspect filter. Filters must be specific,
		// and cannot use wildcards.
		virtual void received_announce(const Bytes& destination_hash, const Identity& announced_identity, const Bytes& app_data) = 0;
		std::string& aspect_filter() { return _aspect_filter; }
	private:
		std::string _aspect_filter;
	};
	using HAnnounceHandler = std::shared_ptr<AnnounceHandler>;

    /*
    Through static methods of this class you can interact with the
    Transport system of Reticulum.
    */
	class Transport {

	public:
		class Callbacks {
		public:
			using receive_packet = void(*)(const Bytes& raw, const Interface& interface);
			using transmit_packet = void(*)(const Bytes& raw, const Interface& interface);
			using filter_packet = bool(*)(const Packet& packet);
		public:
			receive_packet _receive_packet = nullptr;
			transmit_packet _transmit_packet = nullptr;
			filter_packet _filter_packet = nullptr;
		friend class Transport;
		};

	public:

		class PacketEntry {
		public:
			PacketEntry() {}
			PacketEntry(const Bytes& raw, double sent_at, const Bytes& destination_hash) :
				_raw(raw),
				_sent_at(sent_at),
				_destination_hash(destination_hash)
			{
			}
			PacketEntry(const Packet& packet) :
				_raw(packet.raw()),
				_sent_at(packet.sent_at()),
				_destination_hash(packet.destination_hash()),
				_receiving_interface(packet.receiving_interface())
			{
			}
		public:
			Bytes _raw;
			double _sent_at = 0;
			Bytes _destination_hash;
			Interface _receiving_interface = {Type::NONE};
			bool _cached = false;
#ifndef NDEBUG
			inline std::string debugString() const {
				std::string dump;
				dump = "PacketEntry: destination_hash=" + _destination_hash.toHex() +
					" sent_at=" + std::to_string(_sent_at);
				return dump;
			}
#endif
		};

		// ── Multi-Path Path Table ───────────────────────────────────────
		// Each announce inserts a PathEntry (no quality gate — all valid
		// announces coexist).  At forwarding time, select_path() picks the
		// best entry by score = bitrate / (hops+1).
		// Replaces the old single-entry DestinationEntry path table.
		class PathEntry {
		public:
			PathEntry() {}
			PathEntry(double timestamp, const Bytes& next_hop, uint8_t hops, double expires, const Bytes& receiving_interface, const Bytes& packet_hash) :
				timestamp(timestamp),
				next_hop(next_hop),
				hops(hops),
				expires(expires),
				receiving_interface(receiving_interface),
				packet_hash(packet_hash)
			{
			}
			/// Score = bitrate / (hops+1).  Higher is better.
			/// Falls back to 1000 bps when interface bitrate is unknown.
			double score(uint32_t iface_bitrate) const {
				if (iface_bitrate == 0) iface_bitrate = 1000;
				return (double)iface_bitrate / (double)(hops + 1);
			}
			inline bool is_expired(double now) const { return now >= expires; }

		public:
			double timestamp = 0;
			Bytes next_hop;
			uint8_t hops = 0;
			double expires = 0;
			Bytes receiving_interface;   // interface hash
			Bytes packet_hash;           // for per-dest dedup
#ifndef NDEBUG
			inline std::string debugString() const {
				std::string dump;
				dump = "PathEntry: ts=" + std::to_string(timestamp) +
					" nh=" + next_hop.toHex().substr(0,8) +
					" hops=" + std::to_string(hops) +
					" exp=" + std::to_string(expires) +
					" iface=" + receiving_interface.toHex().substr(0,8) +
					" pkt=" + packet_hash.toHex().substr(0,8);
				return dump;
			}
#endif
		};

		/// Max alternative paths stored per destination (N=3).
		static const size_t MAX_PATHS_PER_DEST = 3;
		/// Max entries in the global anti-replay blob set.
		static const size_t MAX_GLOBAL_BLOBS = 16;

		// ── Legacy DestinationEntry (kept for tunnel path serialization) ──
		// CBA TODO Analyze safety of using Interface references here
		// CBA TODO Analyze safety of using Packet references here
		class DestinationEntry {
		public:
			DestinationEntry() {}
			DestinationEntry(double timestamp, const Bytes& received_from, uint8_t announce_hops, double expires, const std::set<Bytes>& random_blobs, const Bytes& receiving_interface, const Bytes& packet) :
				_timestamp(timestamp),
				_received_from(received_from),
				_hops(announce_hops),
				_expires(expires),
				_random_blobs(random_blobs),
				_receiving_interface(receiving_interface),
				_announce_packet(packet)
			{
			}
		public:
			inline Interface receiving_interface() const { return find_interface_from_hash(_receiving_interface); }
			inline Packet announce_packet() const { return get_cached_packet(_announce_packet); }
		public:
			double _timestamp = 0;
			Bytes _received_from;
			uint8_t _hops = 0;
			double _expires = 0;
			std::set<Bytes> _random_blobs;
			//Interface _receiving_interface = {Type::NONE};
			Bytes _receiving_interface;
			//const Packet& _announce_packet;
			//Packet _announce_packet = {Type::NONE};
			Bytes _announce_packet;
			inline bool operator < (const DestinationEntry& entry) const {
				// sort by ascending timestamp (oldest entries at the top)
				return _timestamp < entry._timestamp;
			}
#ifndef NDEBUG
			inline std::string debugString() const {
				std::string dump;
				dump = "DestinationEntry: timestamp=" + std::to_string(_timestamp) +
					" received_from=" + _received_from.toHex() +
					" hops=" + std::to_string(_hops) +
					" expires=" + std::to_string(_expires) +
					//" random_blobs=" + _random_blobs +
					" receiving_interface=" + _receiving_interface.toHex() +
					" announce_packet=" + _announce_packet.toHex();
				dump += " random_blobs=(";
				for (auto& blob : _random_blobs) {
					dump += blob.toHex() + ",";
				}
				dump += ")";
				return dump;
			}
#endif
		};

		// CBA TODO Analyze safety of using Inrerface references here
		// CBA TODO Analyze safety of using Packet references here
		class AnnounceEntry {
		public:
			AnnounceEntry(double timestamp, double retransmit_timeout, uint8_t retries, const Bytes& received_from, uint8_t hops, const Packet& packet, uint8_t local_rebroadcasts, bool block_rebroadcasts, const Interface& attached_interface) :
				_timestamp(timestamp),
				_retransmit_timeout(retransmit_timeout),
				_retries(retries),
				_received_from(received_from),
				_hops(hops),
				_packet(packet),
				_local_rebroadcasts(local_rebroadcasts),
				_block_rebroadcasts(block_rebroadcasts),
				_attached_interface(attached_interface)
			{
			}
		public:
			double _timestamp = 0;
			double _retransmit_timeout = 0;
			uint8_t _retries = 0;
			const Bytes _received_from;
			uint8_t _hops = 0;
			// CBA Storing packet reference causes memory issues, presumably because orignal packet is being destroyed
			//  MUST use instance instad of reference!!!
			//const Packet& _packet;
			const Packet _packet = {Type::NONE};
			uint8_t _local_rebroadcasts = 0;
			bool _block_rebroadcasts = false;
			const Interface _attached_interface = {Type::NONE};
		};

		// CBA TODO Analyze safety of using Inrerface references here
		class LinkEntry {
		public:
			LinkEntry(double timestamp, const Bytes& next_hop, const Interface& outbound_interface, uint8_t remaining_hops, const Interface& receiving_interface, uint8_t hops, const Bytes& destination_hash, bool validated, double proof_timeout) :
				_timestamp(timestamp),
				_next_hop(next_hop),
				_outbound_interface(outbound_interface),
				_remaining_hops(remaining_hops),
				_receiving_interface(receiving_interface),
				_hops(hops),
				_destination_hash(destination_hash),
				_validated(validated),
				_proof_timeout(proof_timeout)
			{
			}
		public:
			double _timestamp = 0;
			const Bytes _next_hop;
			const Interface _outbound_interface = {Type::NONE};
			uint8_t _remaining_hops = 0;
			Interface _receiving_interface = {Type::NONE};
			uint8_t _hops = 0;
			const Bytes _destination_hash;
			bool _validated = false;
			double _proof_timeout = 0;
		};

		// CBA TODO Analyze safety of using Inrerface references here
		class ReverseEntry {
		public:
			ReverseEntry(const Interface& receiving_interface, const Interface& outbound_interface, double timestamp) :
				_receiving_interface(receiving_interface),
				_outbound_interface(outbound_interface),
				_timestamp(timestamp)
			{
			}
		public:
			Interface _receiving_interface = {Type::NONE};
			Interface _outbound_interface = {Type::NONE};
			double _timestamp = 0;
		};

		// CBA TODO Analyze safety of using Inrerface references here
		// A path request forwarded on behalf of others (RETICULUM_BEHAVIOUR.md
		// §2): who is waiting for the answer, and until when.
		class PathRequestEntry {
		public:
			PathRequestEntry(const Bytes& destination_hash, double timeout, const Interface& requesting_interface) :
				_destination_hash(destination_hash),
				_timeout(timeout),
				_requesting_interfaces{requesting_interface}
			{
			}
		public:
			Bytes _destination_hash;
			double _timeout = 0;
			std::vector<Interface> _requesting_interfaces;
		};

/*
		// CBA TODO Analyze safety of using Inrerface references here
		class SerialisedEntry {
		public:
			SerialisedEntry(const Bytes& destination_hash, double timestamp, const Bytes& received_from, uint8_t announce_hops, double expires, const std::set<Bytes>& random_blobs, Interface& receiving_interface, const Packet& packet) :
				_destination_hash(destination_hash),
				_timestamp(timestamp),
				_hops(announce_hops),
				_expires(expires),
				_random_blobs(random_blobs),
				_receiving_interface(receiving_interface),
				_announce_packet(packet)
			{
			}
		public:
			const Bytes _destination_hash;
			double _timestamp = 0;
			const Bytes _received_from;
			uint8_t _hops = 0;
			double _expires = 0;
			std::set<Bytes> _random_blobs;
			Interface _receiving_interface = {Type::NONE};
			Packet _announce_packet = {Type::NONE};
		};
*/

		// CBA TODO Analyze safety of using Inrerface references here
		class TunnelEntry {
		public:
			TunnelEntry(const Bytes& tunnel_id, const Bytes& interface_hash, double expires) :
				_tunnel_id(tunnel_id),
				_interface_hash(interface_hash),
				_expires(expires)
			{
			}
		public:
			const Bytes _tunnel_id;
			const Bytes _interface_hash;
			std::map<Bytes, DestinationEntry> _serialised_paths;
			double _expires = 0;
		};

		class RateEntry {
		public:
			RateEntry(double now) :
				_last(now)
			{
				_timestamps.push_back(now);
			}
		public:
			double _last = 0.0;
			double _rate_violations = 0.0;
			double _blocked_until = 0.0;
			std::vector<double> _timestamps;
		};

	public:
		static void start(const Reticulum& reticulum_instance);
		static void loop();
		static void jobs();
		static void transmit(Interface& interface, const Bytes& raw);
		static bool outbound(Packet& packet);
		static bool packet_filter(const Packet& packet);
		//static void inbound(const Bytes& raw, const Interface& interface = {Type::NONE});
		static void inbound(const Bytes& raw, const Interface& interface);
		static void inbound(const Bytes& raw);
		static void synthesize_tunnel(const Interface& interface);
		static void tunnel_synthesize_handler(const Bytes& data, const Packet& packet);
		static void handle_tunnel(const Bytes& tunnel_id, const Interface& interface);
		static void register_interface(Interface& interface);
		static void deregister_interface(const Interface& interface);
		// A peer left an interface that the next peer will reuse (a Bluetooth
		// slot): forget the paths, links and reverse entries through it
		// (RETICULUM_BEHAVIOUR.md §4). Returns how many.
		static size_t forget_interface_routes(const Interface& interface);
		// Path requests we forward for others (RETICULUM_BEHAVIOUR.md §2):
		// remember who asked, and answer them when the announce arrives.
		static void remember_asker(const Bytes& destination_hash, const Interface& asker);
		static void answer_forwarded_path_requests(const Packet& announce);
		static void register_local_client_interface(Interface& interface);
		inline static const std::map<Bytes, Interface&> get_interfaces() { return _interfaces; }
		static void register_destination(Destination& destination);
		static void deregister_destination(const Destination& destination);
		static void register_link(Link& link);
		static void activate_link(Link& link);
		static void register_announce_handler(HAnnounceHandler handler);
		static void deregister_announce_handler(HAnnounceHandler handler);
		static Interface find_interface_from_hash(const Bytes& interface_hash);
		static bool should_cache_packet(const Packet& packet);
		static bool cache_packet(const Packet& packet, bool force_cache = false);
		static Packet get_cached_packet(const Bytes& packet_hash);
		static bool clear_cached_packet(const Bytes& packet_hash);
		static bool cache_request_packet(const Packet& packet);
		static void cache_request(const Bytes& packet_hash, const Destination& destination);
		static bool remove_path(const Bytes& destination_hash);
		static bool has_path(const Bytes& destination_hash);
		static uint8_t hops_to(const Bytes& destination_hash);
		static Bytes next_hop(const Bytes& destination_hash);
		static Interface next_hop_interface(const Bytes& destination_hash);
		static uint32_t next_hop_interface_bitrate(const Bytes& destination_hash);
		static uint16_t next_hop_interface_hw_mtu(const Bytes& destination_hash);
		static double next_hop_per_bit_latency(const Bytes& destination_hash);
		static double next_hop_per_byte_latency(const Bytes& destination_hash);
		static double first_hop_timeout(const Bytes& destination_hash);
		static double extra_link_proof_timeout(const Interface& interface);
		static bool expire_path(const Bytes& destination_hash);
		static bool mark_path_unresponsive(const Bytes& destination_hash, const Bytes& blocked_interface = {});
		//static void request_path(const Bytes& destination_hash, const Interface& on_interface = {Type::NONE}, const Bytes& tag = {}, bool recursive = false);
		static void request_path(const Bytes& destination_hash, const Interface& on_interface, const Bytes& tag = {}, bool recursive = false);
		static void request_path(const Bytes& destination_hash);
		static void path_request_handler(const Bytes& data, const Packet& packet);
		static void path_request(const Bytes& destination_hash, bool is_from_local_client, const Interface& attached_interface, const Bytes& requestor_transport_id = {}, const Bytes& tag = {}, const Bytes& extension = {});
		// Stamps on path requests and own announces (RETICULUM_BEHAVIOUR.md §10).
		static void send_path_request(const Bytes& destination_hash, const Interface& on_interface, const Bytes& tag, bool recursive, const Bytes& extension);
		static void forward_path_request(const Bytes& destination_hash, const Interface& attached_interface, bool recursive, const Bytes& tag, const Bytes& extension);
		// search false: an announce that doesn't go out now. Its stamp is not
		// searched for, but the web flasher can give one (StampExchange.h).
		static void stamp_announces(const Destination& destination, std::function<void()> announce_again, bool search = true);
		static void stamp_jobs();
		// The stamp materials of own announces that have no stamp yet.
		static std::vector<Bytes> announce_stamps_needed();
		// A stamp the web flasher found. Returns a StampExchange.h answer.
		static uint8_t give_announce_stamp(const Bytes& destination_hash, const uint8_t* stamp);
		static bool detach_interfaces();
		static void drop_announce_queues();
		static bool announce_cap_allows(const Interface& interface, const Packet& announce, double now);
		static void process_announce_queues();
		static uint64_t announce_emitted(const Packet& packet);
		static void write_packet_hashlist();
		static bool read_path_table();
		static bool write_path_table();
		static void read_tunnel_table();
		static void write_tunnel_table();
		static void persist_data();
		static void clean_caches();
		static void clean_cache_files();   // flash side of the announce cache
		static void release_held_announces();
		static size_t ingress_held_count();
		static uint32_t ingress_dropped_count();
		static void clear_caches_in_memory();   // aggressive in-memory cache clearing for heap pressure
		static void dump_stats();
		static void dump_whitelists();
		static void exit_handler();

		static uint16_t remove_reverse_entries(const std::vector<Bytes>& hashes);
		static uint16_t remove_links(const std::vector<Bytes>& hashes);
		static uint16_t remove_paths(const std::vector<Bytes>& hashes);
		static uint16_t remove_discovery_path_requests(const std::vector<Bytes>& hashes);
		static uint16_t remove_tunnels(const std::vector<Bytes>& hashes);

		static Destination find_destination_from_hash(const Bytes& destination_hash);
		static bool is_whitelisted_packet_address(const Bytes& destination_hash);
		static bool packet_contains_whitelisted_address(const Packet& packet);
		static const char* packet_whitelist_annotation(const Packet& packet);

		// CBA
		static void cull_path_table();

		/// Select the best non-expired path for a destination by score = bitrate/(hops+1).
		/// Returns nullptr if no valid path exists.
		static const PathEntry* select_path(const Bytes& destination_hash);

		/// Return all non-expired path entries for a destination, sorted by
		/// score descending (best first).  Used by outbound hedging to walk
		/// paths in quality order, stopping at the first fresh one.
		static std::vector<PathEntry> select_all_paths(const Bytes& destination_hash);

		// getters/setters
		static inline void set_receive_packet_callback(Callbacks::receive_packet callback) { _callbacks._receive_packet = callback; }
		static inline void set_transmit_packet_callback(Callbacks::transmit_packet callback) { _callbacks._transmit_packet = callback; }
		static inline void set_filter_packet_callback(Callbacks::filter_packet callback) { _callbacks._filter_packet = callback; }
		static inline const Reticulum& reticulum() { return _owner; }
		static inline const Identity& identity() { return _identity; }
		inline static uint16_t path_table_maxsize() { return _path_table_maxsize; }
		inline static void path_table_maxsize(uint16_t path_table_maxsize) { _path_table_maxsize = path_table_maxsize; }
		inline static uint16_t probe_destination_enabled() { return _path_table_maxpersist; }
		inline static void path_table_maxpersist(uint16_t path_table_maxpersist) { _path_table_maxpersist = path_table_maxpersist; }
		// CBA TEST
		static inline void identity(Identity& identity) { _identity = identity; }

		inline static const std::map<Bytes, std::deque<PathEntry>>& get_destination_table() { return _destination_table; }
		inline static const std::vector<std::pair<Bytes, RateEntry>>& get_announce_rate_table() { return _announce_rate_table; }
		inline static const std::map<Bytes, LinkEntry>& get_link_table() { return _link_table; }

	private:
		// CBA MUST use references to interfaces here in order for virtul overrides for send/receive to work
#if defined(INTERFACES_SET)
		// set sorted, can use find
		//static std::set<std::reference_wrapper<const Interface>, std::less<const Interface>> _interfaces;           // All active interfaces
		static std::set<std::reference_wrapper<Interface>, std::less<Interface>> _interfaces;           // All active interfaces
#elif defined(INTERFACES_LIST)
		// list is unsorted, can't use find
		static std::list<std::reference_wrapper<Interface>> _interfaces;           // All active interfaces
#elif defined(INTERFACES_MAP)
		// map is sorted, can use find
		static std::map<Bytes, Interface&> _interfaces;           // All active interfaces
#endif
#if defined(DESTINATIONS_SET)
		static std::set<Destination> _destinations;           // All active destinations
#elif defined(DESTINATIONS_MAP)
		static std::map<Bytes, Destination> _destinations;           // All active destinations
#endif
		// CBA TODO: Reconsider using std::set for enforcing uniqueness. Maybe consider std::map keyed on hash instead
		static std::set<Link> _pending_links;           // Links that are being established
		static std::set<Link> _active_links;           // Links that are active
		static std::vector<Bytes> _packet_hashlist;           // Flat vector for duplicate detection (linear search, no fragmentation)
		static std::list<PacketReceipt> _receipts;           // Receipts of all outgoing packets for proof processing

		// TODO: "destination_table" should really be renamed to "path_table"
		// Notes on memory usage: 1 megabyte of memory can store approximately
		// 55.100 path table entries or approximately 22.300 link table entries.

		static std::map<Bytes, AnnounceEntry> _announce_table;           // A table for storing announces currently waiting to be retransmitted
		// Multi-path path table: dest_hash → deque of PathEntry (newest-first, max N=3)
		static std::map<Bytes, std::deque<PathEntry>> _destination_table;
		// Announces behind current paths, kept in RAM (PSRAM on the V4) so a
		// path request can be answered without a flash write per announce.
		// write_path_table() puts the ones behind persisted paths on flash, and
		// get_cached_packet() falls back to flash for paths restored at boot.
		// Flat vector: bounded by the path table, linear search is fine.
		struct CachedAnnounce {
			Bytes packet_hash;
			Bytes raw;
			double sent_at = 0;
			bool on_flash = false;
		};
		static std::vector<CachedAnnounce> _announce_cache;
		static bool path_references_packet(const Bytes& packet_hash);
		static void prune_announce_cache();
		static void persist_cached_announce(const Bytes& packet_hash);
		// Global anti-replay blob vector (capped at MAX_GLOBAL_BLOBS, linear search OK at N=8)
		static std::vector<Bytes> _global_blobs;
		static std::vector<std::pair<Bytes, ReverseEntry>> _reverse_table;           // Flat vector for proof/reply routing (no tree nodes)
		static std::map<Bytes, LinkEntry> _link_table;           // A lookup table containing hops for links
		static std::map<Bytes, AnnounceEntry> _held_announces;           // A table containing temporarily held announce-table entries
		static std::set<HAnnounceHandler> _announce_handlers;           // A table storing externally registered announce handlers
		static std::map<Bytes, TunnelEntry> _tunnels;           // A table storing tunnels to other transport instances
		static std::vector<std::pair<Bytes, RateEntry>> _announce_rate_table;           // Flat vector for announce rate tracking (no tree nodes)
		static std::vector<std::pair<Bytes, double>> _path_requests;           // Flat vector for path request timestamps (no tree nodes)

		static std::vector<std::pair<Bytes, PathRequestEntry>> _discovery_path_requests;       // Flat vector for waiting path requests (no tree nodes)
		static std::set<Bytes> _discovery_pr_tags;       // A table for keeping track of tagged path requests

		// Transport control destinations are used
		// for control purposes like path requests
		static std::set<Destination> _control_destinations;
		static std::set<Bytes> _control_hashes;

		// Interfaces for communicating with
		// local clients connected to a shared
		// Reticulum instance


		static std::map<Bytes, Bytes> _pending_local_path_requests;

		// CBA
		static std::map<Bytes, PacketEntry> _packet_table;           // A lookup table containing announce packets for known paths
		static std::set<Bytes> _known_cached_packet_hashes;          // Packet hashes confirmed cached in this boot



		static double _start_time;
		static bool _jobs_locked;
		// Holds _jobs_locked for one inbound()/outbound() call and clears it on
		// every way out. Every return has to clear it: the returns that did
		// not left jobs() — announce rebroadcasts, table culls — stopped until
		// some other packet went all the way through.
		struct JobsLock {
			JobsLock() { _jobs_locked = true; }
			~JobsLock() { _jobs_locked = false; }
		};
		static bool _jobs_running;
		static float _job_interval;
		static double _jobs_last_run;
		static double _links_last_checked;
		static float _links_check_interval;
		static double _receipts_last_checked;
		static float _receipts_check_interval;
		static double _announces_last_checked;
		static float _announces_check_interval;
		static double _tables_last_culled;
		static float _tables_cull_interval;
		static bool _saving_path_table;
		static uint16_t _hashlist_maxsize;
		static uint16_t _max_pr_tags;

		// CBA
		static uint16_t _path_table_maxsize;
		static uint16_t _path_table_maxpersist;
		static double _last_saved;
		static float _save_interval;
		static uint32_t _destination_table_crc;

		static Reticulum _owner;
		static Identity _identity;

		// CBA
		static Callbacks _callbacks;

		// CBA Stats
		static uint32_t _packets_sent;
		static uint32_t _packets_received;
		static uint32_t _destinations_added;
		static size_t _last_memory;
		static size_t _last_flash;
	};

	template <typename M, typename S> 
	void MapToValues(const M& m, S& s) {
		for (typename M::const_iterator it = m.begin(); it != m.end(); ++it) {
			s.insert(it->second);
		}
	}

	template <typename M, typename S> 
	void MapToPairs(const M& m, S& s) {
		for (typename M::const_iterator it = m.begin(); it != m.end(); ++it) {
			s.push_back(*it);
		}
	}
}
