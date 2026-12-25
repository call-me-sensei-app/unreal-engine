// Copyright Call Me Sensei / Unreal Engine Fork Contributors.
// UnrealNanoWeb Optional Side-Module: Net-Lite Binary Replication Codec (nano_net.wasm).
// Compiled as a standalone zero-import Wasm32 module (~1.5 KB Brotli).
// OFFLINE GAMES DO NOT INCLUDE THIS MODULE OR nano_net_transport.js (LITERALLY 0 BYTES!).

#include <stdint.h>

#define NANO_EXPORT __attribute__((visibility("default")))

namespace
{
	static constexpr int MAX_PACKET_BYTES = 1024;
	static uint8_t GTxBuf[MAX_PACKET_BYTES];
	static uint8_t GRxBuf[MAX_PACKET_BYTES];
	static uint32_t GSeq = 0;
	static uint32_t GTxBytesTotal = 0;
	static uint32_t GPacketCount = 0;
	static int GLastRxCount = 0;

	static inline void PutU16(uint8_t* p, uint16_t v)
	{
		p[0] = (uint8_t)(v & 0xFFu);
		p[1] = (uint8_t)((v >> 8) & 0xFFu);
	}

	static inline bool IsFinite(float x) { return (x == x) && ((x - x) == 0.0f); }

	static inline uint16_t GetU16(const uint8_t* p)
	{
		return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
	}

	static inline int16_t QuantizePos(float v)
	{
		if (!IsFinite(v)) return 0;
		// 0.1 cm precision within [-3276.7, +3276.7] cm
		float s = v * 10.0f;
		if (s > 32767.0f) s = 32767.0f;
		if (s < -32767.0f) s = -32767.0f;
		return (int16_t)s;
	}

	static inline uint16_t QuantizeYaw(float deg)
	{
		if (!IsFinite(deg)) return 0;
		deg -= 360.0f * __builtin_floorf(deg * (1.0f / 360.0f));
		if (deg < 0.0f) deg = 0.0f;
		if (deg >= 360.0f) deg = 0.0f;
		return (uint16_t)(deg * (65535.0f / 360.0f));
	}
}

extern "C"
{
	NANO_EXPORT void net_init()
	{
		GSeq = 0;
		GTxBytesTotal = 0;
		GPacketCount = 0;
		GLastRxCount = 0;
	}

	// Quantized 9-byte actor state snapshot header + N * 11-byte actor records
	NANO_EXPORT int net_begin_snapshot(uint32_t tickMs)
	{
		GSeq++;
		GTxBuf[0] = 0x4E; // 'N'
		GTxBuf[1] = 0x50; // 'P'
		PutU16(GTxBuf + 2, (uint16_t)(GSeq & 0xFFFFu));
		GTxBuf[4] = (uint8_t)(tickMs & 0xFFu);
		GTxBuf[5] = (uint8_t)((tickMs >> 8) & 0xFFu);
		GTxBuf[6] = (uint8_t)((tickMs >> 16) & 0xFFu);
		GTxBuf[7] = (uint8_t)((tickMs >> 24) & 0xFFu);
		GTxBuf[8] = 0; // entity count
		return 9;
	}

	NANO_EXPORT int net_append_actor(int offset, uint16_t actorId, float x, float y, float z, float yawDeg, uint8_t animId)
	{
		if (offset < 9 || ((offset - 9) % 11) != 0 || offset > MAX_PACKET_BYTES - 11 || GTxBuf[8] == 255) return offset;
		PutU16(GTxBuf + offset + 0, actorId);
		PutU16(GTxBuf + offset + 2, (uint16_t)QuantizePos(x));
		PutU16(GTxBuf + offset + 4, (uint16_t)QuantizePos(y));
		PutU16(GTxBuf + offset + 6, (uint16_t)QuantizePos(z));
		PutU16(GTxBuf + offset + 8, QuantizeYaw(yawDeg));
		GTxBuf[offset + 10] = animId;
		GTxBuf[8] = (uint8_t)(GTxBuf[8] + 1);
		return offset + 11;
	}

	NANO_EXPORT int net_commit_snapshot(int totalBytes)
	{
		if (totalBytes < 9 || totalBytes > MAX_PACKET_BYTES) return -1;
		GPacketCount++;
		GTxBytesTotal += (uint32_t)totalBytes;
		return totalBytes;
	}

	// Bidirectional receive: validate an incoming snapshot in GRxBuf and return actor count (or -1 if invalid)
	NANO_EXPORT int net_decode_rx_count(int rxBytes)
	{
		GLastRxCount = 0;
		if (rxBytes < 9 || rxBytes > MAX_PACKET_BYTES) return -1;
		if (GRxBuf[0] != 0x4E || GRxBuf[1] != 0x50) return -1;
		int count = (int)GRxBuf[8];
		if (9 + count * 11 > rxBytes) return -1;
		GLastRxCount = count;
		return count;
	}

	NANO_EXPORT int net_decode_rx_actor_id(int index)
	{
		if (index < 0 || index >= GLastRxCount || 9 + (index + 1) * 11 > MAX_PACKET_BYTES) return -1;
		return (int)GetU16(GRxBuf + 9 + index * 11);
	}

	NANO_EXPORT uint8_t* net_get_tx_buffer() { return GTxBuf; }
	NANO_EXPORT uint8_t* net_get_rx_buffer() { return GRxBuf; }
	NANO_EXPORT uint32_t net_get_tx_bytes() { return GTxBytesTotal; }
	NANO_EXPORT uint32_t net_get_packets() { return GPacketCount; }
}
