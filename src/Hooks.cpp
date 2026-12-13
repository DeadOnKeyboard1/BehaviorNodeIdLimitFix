#include "Hooks.h"
#include "GraphPerformance.h"
#include "GraphCache.h"
#include "GraphLifecycle.h"
#include "GraphSlimming.h"
#include "InstanceTopology.h"
#include "TransitionMap.h"

#include "REX/W32/KERNEL32.h"
#include <hde64.h>
#include <atomic>
#include <bit>
#include <bitset>
#include <chrono>
#include <format>
#include <mutex>
#include <new>
#include <utility>

namespace
{
	using hkMapBase = TransitionMap::Table;

	struct NodeChildInfo
	{
		RE::hkbNode* node;
		void*        nodeInfo;
	};
	static_assert(sizeof(NodeChildInfo) == 0x10);

	struct RawHkArray
	{
		NodeChildInfo* data;
		std::int32_t   size;
		std::int32_t   capacityAndFlags;
	};
	static_assert(sizeof(RawHkArray) == 0x10);

	struct NodeChildrenInfo
	{
		RawHkArray*   children;
		std::uint64_t flags;
	};
	static_assert(sizeof(NodeChildrenInfo) == 0x10);

	// Verified Havok / BShkb offsets across Skyrim SE 1.5.97 / AE 1.6.1170 / AE 1.7.104
	static_assert(offsetof(RE::hkbNode, id) == 0x40);
	static_assert(std::is_same_v<decltype(RE::hkbNode::id), std::uint16_t>);
	static_assert(offsetof(RE::hkbBehaviorGraph, rootGenerator) == 0x80);
	static_assert(offsetof(RE::hkbBehaviorGraph, globalTransitionData) == 0xB0);
	static_assert(offsetof(RE::hkbBehaviorGraph, activeNodes) == 0x98);
	static_assert(offsetof(RE::hkbBehaviorGraph, numStaticNodes) == 0x128);
	static_assert(offsetof(RE::hkbBehaviorGraph, nextUniqueID) == 0x12A);
	static_assert(offsetof(RE::hkbBehaviorGraph, isActive) == 0x12C);
	static_assert(offsetof(RE::hkbBehaviorGraph, uniqueIDPool) == 0x50);
	static_assert(offsetof(RE::hkbCharacter, behaviorGraph) == 0x58);

	constexpr std::size_t   kGraphNodeThreshold = GraphPlan::nodeThreshold;
	constexpr auto kInvalidNodeId = GraphPlan::invalidId;
	constexpr std::uint32_t kDontDeallocateFlag = 0x80000000u;
	constexpr std::size_t   kGlobalTransitionMapOffset = 0x50;
	constexpr std::uint32_t kArrayCapacityMask = 0x3FFFFFFFu;
	constexpr std::int32_t  kMaxChildrenPerNode = 1'000'000;

	using StateMachineStaticClassFn = const RE::hkClass* (*)();
	using HkMapInsertFn = std::int32_t (*)(hkMapBase* a_map, void* a_alloc, std::uint64_t a_key, std::uint64_t a_val);
	using PreSetupBehaviorGraphFn = bool (*)(void* a_config, RE::hkbCharacter* a_character, void* a_callback);
	using InitNodeIdsFn = void (*)(RE::hkbBehaviorGraph* a_graph);

	const RE::hkClass*      g_stateMachineClass = nullptr;
	const TransitionMap::RuntimeProfile* g_transitionMapProfile = nullptr;
	HkMapInsertFn           g_hkMapInsert = nullptr;
	RE::hkContainerHeapAllocator::Allocator* g_heapAllocator = nullptr;
	std::atomic<PreSetupBehaviorGraphFn> g_origPreSetup{nullptr};
	std::atomic<InitNodeIdsFn>           g_origInitNodeIds{nullptr};
	std::atomic_bool g_preSetupExternalTarget{false};
	std::atomic_bool g_initNodeIdsExternalTarget{false};
	std::mutex g_compactionMutex;

	[[nodiscard]] std::uintptr_t DecodeCallRel32(std::uintptr_t a_callSite) noexcept
	{
		std::int32_t rel{};
		std::memcpy(&rel, reinterpret_cast<const void*>(a_callSite + 1), sizeof(rel));
		const auto nextIp = static_cast<std::intptr_t>(a_callSite) + 5;
		return static_cast<std::uintptr_t>(nextIp + static_cast<std::ptrdiff_t>(rel));
	}

	[[nodiscard]] bool BytesEqual(const std::uint8_t* a_ptr, std::initializer_list<std::uint8_t> a_pattern) noexcept
	{
		std::size_t idx = 0;
		for (const std::uint8_t b : a_pattern) {
			if (a_ptr[idx++] != b) {
				return false;
			}
		}
		return true;
	}

	struct CallBoundaries
	{
		static constexpr std::size_t kMaxBytes = 0x120;
		std::bitset<kMaxBytes> calls;
		std::size_t size{};
	};

	[[nodiscard]] CallBoundaries DecodeCalls(const std::uint8_t* a_bytes, std::size_t a_maxBytes) noexcept
	{
		CallBoundaries result;
		a_maxBytes = (std::min)(a_maxBytes, CallBoundaries::kMaxBytes);
		while (result.size < a_maxBytes) {
			const auto offset = result.size;
			const auto* instruction = a_bytes + offset;
			const auto remaining = a_maxBytes - offset;
			if (remaining >= 4 && BytesEqual(instruction, { 0xCC, 0xCC, 0xCC, 0xCC })) break;
			// HDE64 reads up to 15 bytes. Give it a window that ends at a
			// validated memory boundary even at the end of the scan.
			std::array<std::uint8_t, 16> window{};
			std::memcpy(window.data(), instruction, std::min<std::size_t>(15, remaining));
			hde64s decoded{};
			const auto length = hde64_disasm(window.data(), &decoded);
			if (length == 0 || length > remaining || (decoded.flags & F_ERROR)) break;
			if (length == 5 && instruction[0] == 0xE8) result.calls.set(offset);
			result.size += length;
			if (instruction[0] == 0xC3 || instruction[0] == 0xC2) {
				break;
			}
		}
		return result;
	}

	[[nodiscard]] std::size_t ExecutableBytes(std::uintptr_t a_addr, bool a_gameTextOnly = false) noexcept
	{
		REX::W32::MEMORY_BASIC_INFORMATION mbi{};
		if (!a_addr || REX::W32::VirtualQuery(reinterpret_cast<const void*>(a_addr), &mbi, sizeof(mbi)) == 0) return 0;
		constexpr std::uint32_t kMemCommit = 0x00001000u;
		constexpr std::uint32_t kPageNoAccess = 0x00000001u;
		constexpr std::uint32_t kPageExecuteRead = 0x00000020u;
		constexpr std::uint32_t kPageExecuteReadWrite = 0x00000040u;
		constexpr std::uint32_t kPageExecuteWriteCopy = 0x00000080u;
		constexpr std::uint32_t kPageGuard = 0x00000100u;
		constexpr std::uint32_t kExecuteMask =
			kPageExecuteRead |
			kPageExecuteReadWrite |
			kPageExecuteWriteCopy;

		if (mbi.state != kMemCommit || (mbi.protect & (kPageNoAccess | kPageGuard)) || !(mbi.protect & kExecuteMask)) return 0;
		const auto regionBase = reinterpret_cast<std::uintptr_t>(mbi.baseAddress);
		if (a_addr < regionBase || a_addr - regionBase >= mbi.regionSize) return 0;
		const auto remaining = mbi.regionSize - (a_addr - regionBase);
		if (!a_gameTextOnly) return remaining;
		const auto text = REL::Module::get().segment(REL::Segment::textx);
		const auto textStart = text.address();
		if (a_addr < textStart || a_addr - textStart >= text.size()) return 0;
		return (std::min)(remaining, text.size() - (a_addr - textStart));
	}

	[[nodiscard]] bool IsExecutableTextAddress(std::uintptr_t a_addr) noexcept { return ExecutableBytes(a_addr, true) != 0; }
	[[nodiscard]] bool IsLiveExecutableAddress(std::uintptr_t a_addr) noexcept { return ExecutableBytes(a_addr) != 0; }

	[[nodiscard]] bool HasExactSeHook1Epilogue(const std::uint8_t* a_bytes, std::size_t a_off, std::size_t a_scanSize) noexcept
	{
		if (a_off + 10 > a_scanSize) {
			return false;
		}
		const auto* tail = a_bytes + a_off + 5;
		const bool  hasNopEpilogue = (a_off + 11 <= a_scanSize) && BytesEqual(tail, { 0x90, 0x48, 0x83, 0xC4, 0x48, 0xC3 });
		const bool  hasDirectEpilogue = BytesEqual(tail, { 0x48, 0x83, 0xC4, 0x48, 0xC3 });
		return hasNopEpilogue || hasDirectEpilogue;
	}

	[[nodiscard]] std::optional<std::uintptr_t> FindPreSetupCallSite()
	{
		const std::uintptr_t parentAddr = REL::RelocationID(64209, 65241).address();
		if (!IsExecutableTextAddress(parentAddr)) {
			logger::error("Hook 1 parent relocation (SE 64209 / AE 65241) invalid: 0x{:X}.", parentAddr);
			return std::nullopt;
		}

		const auto*           bytes = reinterpret_cast<const std::uint8_t*>(parentAddr);
		constexpr std::size_t kMaxParentSize = 80;
		const auto            decoded = DecodeCalls(bytes, (std::min)(kMaxParentSize, ExecutableBytes(parentAddr, true)));
		const auto            scanSize = decoded.size;
		constexpr std::size_t kPreferredOffset = 0x3F;

		if (REL::Module::IsAE()) {
			const std::uintptr_t expectedTarget = REL::ID(65232).address();
			if (!IsExecutableTextAddress(expectedTarget)) {
				logger::error("Hook 1 target REL::ID(65232) invalid: 0x{:X}.", expectedTarget);
				return std::nullopt;
			}

			if (decoded.calls[kPreferredOffset]) {
				const std::uintptr_t site = parentAddr + kPreferredOffset;
				if (DecodeCallRel32(site) == expectedTarget) {
					return site;
				}
			}

			std::uintptr_t matchedSite = 0;
			std::size_t    matchCount = 0;
			for (std::size_t off = 0; off + 5 <= scanSize; ++off) {
				if (decoded.calls[off]) {
					const std::uintptr_t site = parentAddr + off;
					if (DecodeCallRel32(site) == expectedTarget) {
						matchedSite = site;
						++matchCount;
					}
				}
			}
			if (matchCount == 1) {
				return matchedSite;
			}

			// Co-load compatibility fallback: chain if another SKSE plugin already wrote a valid trampoline call at +0x3F.
			if (matchCount == 0 && kPreferredOffset >= 5 && kPreferredOffset + 11 <= scanSize &&
				decoded.calls[kPreferredOffset] &&
				BytesEqual(bytes + kPreferredOffset - 5, { 0x48, 0x8D, 0x4C, 0x24, 0x28 }) &&
				BytesEqual(bytes + kPreferredOffset + 5, { 0x90, 0x48, 0x83, 0xC4, 0x48, 0xC3 })) {
				const std::uintptr_t site = parentAddr + kPreferredOffset;
				const std::uintptr_t chainedTarget = DecodeCallRel32(site);
				if (IsLiveExecutableAddress(chainedTarget)) {
					logger::info("Hook 1 (AE): call site +0x{:X} already patched (-> 0x{:X}); chaining existing hook.",
						kPreferredOffset, chainedTarget);
					return site;
				}
			}

			logger::error("Hook 1 (AE) failed to locate unique E8 call to REL::ID(65232) inside REL::ID(65241); matches={}.", matchCount);
			return std::nullopt;
		}

		// SE 1.5.97 (REL::ID 64209):
		// Pass 1: exact `(nop)? add rsp, 0x48; ret` epilogue targeting .text.
		// Pass 2: generic `(nop)? add rsp, imm8; ret` frame epilogue targeting .text.
		// Pass 3: exact epilogue targeting a live trampoline/executable page (hook chaining).
		std::uintptr_t matchedSite = 0;
		std::size_t    matchCount = 0;
		for (std::size_t off = 0; off + 10 <= scanSize; ++off) {
			if (!decoded.calls[off] || !HasExactSeHook1Epilogue(bytes, off, scanSize)) {
				continue;
			}
			if (IsExecutableTextAddress(DecodeCallRel32(parentAddr + off))) {
				matchedSite = parentAddr + off;
				++matchCount;
			}
		}

		if (matchCount == 1) {
			return matchedSite;
		}

		if (matchCount == 0) {
			for (std::size_t off = 0x20; off + 10 <= scanSize; ++off) {
				if (!decoded.calls[off]) {
					continue;
				}
				const auto* tail = bytes + off + 5;
				const auto  checkGenericEpilogue = [](const std::uint8_t* a_ep) noexcept {
					return a_ep[0] == 0x48 && a_ep[1] == 0x83 && a_ep[2] == 0xC4 &&
					       a_ep[3] >= 0x20 && a_ep[3] <= 0x78 && (a_ep[3] % 8u) == 0u &&
					       a_ep[4] == 0xC3;
				};
				const bool hasGeneric =
					checkGenericEpilogue(tail) ||
					((off + 11 <= scanSize) && tail[0] == 0x90 && checkGenericEpilogue(tail + 1));
				if (!hasGeneric) {
					continue;
				}
				if (IsExecutableTextAddress(DecodeCallRel32(parentAddr + off))) {
					matchedSite = parentAddr + off;
					++matchCount;
				}
			}
			if (matchCount == 1) {
				logger::info("Hook 1 (SE) matched generic tail-epilogue call site at +0x{:X}.",
					matchedSite - parentAddr);
				return matchedSite;
			}
		}

		if (matchCount == 0) {
			for (std::size_t off = 0; off + 10 <= scanSize; ++off) {
				if (!decoded.calls[off] || !HasExactSeHook1Epilogue(bytes, off, scanSize)) {
					continue;
				}
				const std::uintptr_t chainedTarget = DecodeCallRel32(parentAddr + off);
				if (IsLiveExecutableAddress(chainedTarget)) {
					matchedSite = parentAddr + off;
					++matchCount;
				}
			}
			if (matchCount == 1) {
				logger::info("Hook 1 (SE): call site +0x{:X} already patched (-> 0x{:X}); chaining existing hook.",
					matchedSite - parentAddr, DecodeCallRel32(matchedSite));
				return matchedSite;
			}
		}

		logger::error("Hook 1 (SE) failed to locate unique tail E8 call inside REL::ID(64209); matches={}.", matchCount);
		return std::nullopt;
	}

	[[nodiscard]] std::optional<std::uintptr_t> FindInitNodeIdsCallSite()
	{
		const std::uintptr_t parentAddr = REL::RelocationID(57921, 58502).address();
		const std::uintptr_t expectedTarget = REL::RelocationID(57796, 58369).address();
		if (!IsExecutableTextAddress(parentAddr) || !IsExecutableTextAddress(expectedTarget)) {
			logger::error("Hook 2 relocation invalid: parent=0x{:X}, target=0x{:X}.", parentAddr, expectedTarget);
			return std::nullopt;
		}

		const auto*           bytes = reinterpret_cast<const std::uint8_t*>(parentAddr);
		const auto decoded = DecodeCalls(bytes, (std::min)(CallBoundaries::kMaxBytes, ExecutableBytes(parentAddr, true)));
		const auto scanLimit = decoded.size;
		constexpr std::size_t kPreferredOffset = 0x70;

		std::uintptr_t matchedSite = 0;
		std::size_t    matchCount = 0;
		for (std::size_t off = 0; off + 5 <= scanLimit; ++off) {
			if (decoded.calls[off]) {
				const std::uintptr_t site = parentAddr + off;
				if (DecodeCallRel32(site) == expectedTarget) {
					matchedSite = site;
					++matchCount;
				}
			}
		}

		if (matchCount == 1) {
			return matchedSite;
		}
		if (matchCount > 1 && decoded.calls[kPreferredOffset] &&
			DecodeCallRel32(parentAddr + kPreferredOffset) == expectedTarget) {
			return parentAddr + kPreferredOffset;
		}

		// Co-load compatibility fallback: chain if another plugin already patched the expected `mov rcx, rsi; call initNodeIds` slot.
		if (matchCount == 0 && kPreferredOffset >= 3 && kPreferredOffset + 12 <= scanLimit &&
			decoded.calls[kPreferredOffset] &&
			BytesEqual(bytes + 0x6D, { 0x48, 0x8B, 0xCE }) &&
			BytesEqual(bytes + 0x75, { 0x48, 0x8B, 0x45, 0x68, 0x48, 0x85, 0xC0 })) {
			const std::uintptr_t site = parentAddr + kPreferredOffset;
			const std::uintptr_t chainedTarget = DecodeCallRel32(site);
			if (IsLiveExecutableAddress(chainedTarget)) {
				logger::info("Hook 2: call site +0x{:X} already patched (-> 0x{:X}); chaining existing hook.",
					kPreferredOffset, chainedTarget);
				return site;
			}
		}

		logger::error("Hook 2 failed to locate E8 call to initNodeIds inside parent function; matches={}.", matchCount);
		return std::nullopt;
	}

	struct TraversalBuffers
	{
		std::vector<RE::hkbNode*> nodes;
		std::vector<std::uint32_t> buckets;
		std::vector<NodeChildInfo> childScratch;
		InstanceTopology::Trace links;
	};

	TraversalBuffers& ThreadTraversalBuffers()
	{
		thread_local TraversalBuffers buffers;
		return buffers;
	}

	struct TraversalLease
	{
		// Give this traversal exclusive ownership. A nested traversal gets
		// independent buffers even when it runs on the same thread.
		TraversalBuffers buffers = std::move(ThreadTraversalBuffers());

		~TraversalLease()
		{
			constexpr std::size_t retainedBytes = 4u << 20;
			auto& cached = ThreadTraversalBuffers();
			const auto vectorBytes = []<class T>(const std::vector<T>& values) { return values.capacity() * sizeof(T); };
			const auto used = vectorBytes(cached.nodes) + vectorBytes(cached.buckets) +
				vectorBytes(cached.childScratch) + cached.links.CapacityBytes();
			auto remaining = retainedBytes - (std::min)(used, retainedBytes);
			const auto retain = [&](auto& target, auto& current, std::size_t oldBytes, std::size_t newBytes) {
				if (newBytes <= oldBytes || newBytes - oldBytes > remaining) return;
				remaining -= newBytes - oldBytes;
				target = std::move(current);
			};
			const auto retainVector = [&](auto& target, auto& current) {
				retain(target, current, vectorBytes(target), vectorBytes(current));
			};
			buffers.nodes.clear();
			buffers.buckets.clear();
			buffers.childScratch.clear();
			buffers.links.Reset(false);
			retainVector(cached.childScratch, buffers.childScratch);
			retainVector(cached.nodes, buffers.nodes);
			retainVector(cached.buckets, buffers.buckets);
			retain(cached.links, buffers.links, cached.links.CapacityBytes(), buffers.links.CapacityBytes());
		}
	};

	// Each bucket stores a four-byte discovery index into the traversal vector.
	class FlatNodeIndex
	{
	public:
		static constexpr std::size_t kMaxBuckets = 2 * GraphPlan::maxNodes;

		FlatNodeIndex(std::size_t a_initialBuckets, std::vector<std::uint32_t>& a_storage) : _buckets(a_storage)
		{
			const auto retained = a_initialBuckets >= 16384 ? (std::min)(_buckets.capacity(), std::size_t{1} << 18) : 0;
			const auto clamped = (std::min)((std::max)(a_initialBuckets, retained), kMaxBuckets);
			std::size_t       cap = 16;
			while (cap < clamped) {
				cap <<= 1;
			}
			_buckets.assign(cap, GraphPlan::noNode);
		}

		std::uint32_t FindOrAdd(RE::hkbNode* a_ptr, std::vector<RE::hkbNode*>& a_nodes)
		{
			auto slot = FindSlot(a_ptr, a_nodes);
			if (_buckets[slot] != GraphPlan::noNode) return _buckets[slot];
			if ((a_nodes.size() + 1) * 2 > _buckets.size()) {
				if (_buckets.size() == kMaxBuckets) return GraphPlan::noNode;
				Rehash(a_nodes);
				slot = FindSlot(a_ptr, a_nodes);
			}
			const auto index = static_cast<std::uint32_t>(a_nodes.size());
			a_nodes.push_back(a_ptr);
			_buckets[slot] = index;
			return index;
		}

	private:
		[[nodiscard]] static std::size_t hashPtr(const void* a_ptr) noexcept
		{
			std::uint64_t x = reinterpret_cast<std::uintptr_t>(a_ptr);
			x ^= x >> 30;
			x *= 0xbf58476d1ce4e5b9ULL;
			x ^= x >> 27;
			x *= 0x94d049bb133111ebULL;
			x ^= x >> 31;
			return static_cast<std::size_t>(x);
		}

		std::size_t FindSlot(RE::hkbNode* a_ptr, const std::vector<RE::hkbNode*>& a_nodes) const noexcept
		{
			const auto mask = _buckets.size() - 1;
			auto slot = hashPtr(a_ptr) & mask;
			while (_buckets[slot] != GraphPlan::noNode && a_nodes[_buckets[slot]] != a_ptr) {
				slot = (slot + 1) & mask;
			}
			return slot;
		}

		void Rehash(const std::vector<RE::hkbNode*>& a_nodes)
		{
			_buckets.assign(_buckets.size() * 2, GraphPlan::noNode);
			for (std::uint32_t index = 0; index < a_nodes.size(); ++index) {
				_buckets[FindSlot(a_nodes[index], a_nodes)] = index;
			}
		}

		std::vector<std::uint32_t>& _buckets;
	};

	[[nodiscard]] bool WritableSpan(std::uintptr_t address, std::size_t bytes, std::size_t alignment) noexcept;
	[[nodiscard]] bool ReadableSpan(std::uintptr_t address, std::size_t bytes, std::size_t alignment) noexcept;

	// The native getChildren implementations grow through the Havok heap
	// allocator. Its array reserve clears the non-owning bit on replacement.
	struct ChildBufferOwner
	{
		RawHkArray& array;
		const NodeChildInfo* borrowed;
		std::size_t borrowedBytes;
		NodeChildInfo* replacement{};
		std::int32_t replacementBytes{};

		void ValidateReplacement() noexcept
		{
			const auto flags = static_cast<std::uint32_t>(array.capacityAndFlags);
			const auto capacity = flags & kArrayCapacityMask;
			if ((flags & kDontDeallocateFlag) || !array.data || !capacity ||
				capacity > static_cast<std::uint32_t>(INT32_MAX / sizeof(NodeChildInfo))) return;
			const auto address = reinterpret_cast<std::uintptr_t>(array.data);
			const auto bytes = capacity * sizeof(NodeChildInfo);
			if (GraphPlan::BuffersOverlap(address, bytes, reinterpret_cast<std::uintptr_t>(borrowed), borrowedBytes) ||
				!WritableSpan(address, bytes, alignof(NodeChildInfo))) return;
			replacement = array.data;
			replacementBytes = static_cast<std::int32_t>(bytes);
		}

		~ChildBufferOwner()
		{
			if (replacement) g_heapAllocator->BufFree(replacement, replacementBytes);
		}
	};

	struct VerifiedClass
	{
		const std::uintptr_t* table{};
		std::uintptr_t classMethod{};

		[[nodiscard]] bool Matches(const std::uintptr_t* vtable) const noexcept
		{
			return table && vtable == table && vtable[1] == classMethod;
		}
	};

	struct VerifiedNodeWrapper
	{
		VerifiedClass cls{};
		std::uintptr_t slot8{};
		std::uintptr_t slot9{};
		bool skipIfNull{};

		[[nodiscard]] bool Matches(const std::uintptr_t* vtable) const noexcept
		{
			return slot8 && slot9 && cls.Matches(vtable) && vtable[8] == slot8 && vtable[9] == slot9;
		}
	};

	struct VerifiedPtrArray
	{
		VerifiedClass cls{};
		std::uintptr_t slot8{};
		std::uintptr_t slot9{};
		std::size_t arrayOffset{};
		std::size_t countOffset{};

		[[nodiscard]] bool Matches(const std::uintptr_t* vtable) const noexcept
		{
			return slot8 && slot9 && cls.Matches(vtable) && vtable[8] == slot8 && vtable[9] == slot9;
		}
	};

	struct LeafMethods
	{
		std::uintptr_t bound{};
		std::uintptr_t children{};
		std::uintptr_t nullClassMethod{};
		VerifiedClass clip{};
		VerifiedClass evalExpr{};
		VerifiedClass tweener{};
		VerifiedClass modGen{};
		std::uintptr_t modGenChildrenMethod{};
		VerifiedClass blendTransition{};
		std::uintptr_t blendTransitionChildrenMethod{};
		VerifiedClass stateMachine{};
		std::array<VerifiedNodeWrapper, 4> singleChildWrappers{};
		std::array<VerifiedPtrArray, 2> ptrArrayContainers{};
		std::array<VerifiedClass, 11> extraLeaves{};
		std::array<VerifiedClass, 11> nonMachineClasses{};

		[[nodiscard]] std::optional<bool> MatchSingleChild(const std::uintptr_t* table) const noexcept
		{
			if (!table) return std::nullopt;
			for (const auto& wrapper : singleChildWrappers) {
				if (wrapper.Matches(table)) return wrapper.skipIfNull;
			}
			return std::nullopt;
		}

		[[nodiscard]] const VerifiedPtrArray* MatchPtrArray(const std::uintptr_t* table) const noexcept
		{
			if (!table) return nullptr;
			for (const auto& container : ptrArrayContainers) {
				if (container.Matches(table)) return &container;
			}
			return nullptr;
		}

		[[nodiscard]] bool IsVerifiedNonMachineLeafBody(const std::uintptr_t* table) const noexcept
		{
			if (clip.Matches(table) || (nullClassMethod && table[1] == nullClassMethod) ||
				evalExpr.Matches(table) || tweener.Matches(table)) return true;
			for (const auto& leafClass : extraLeaves) {
				if (leafClass.Matches(table)) return true;
			}
			return false;
		}

		[[nodiscard]] bool IsVerifiedNonMachineLeaf(const std::uintptr_t* table) const noexcept
		{
			return table && bound && children && table[8] == bound && table[9] == children &&
				IsVerifiedNonMachineLeafBody(table);
		}

		[[nodiscard]] bool IsVerifiedModGenWithBound(const std::uintptr_t* table) const noexcept
		{
			return modGen.Matches(table) && table[9] == modGenChildrenMethod;
		}

		[[nodiscard]] bool IsVerifiedModGen(const std::uintptr_t* table) const noexcept
		{
			return table && modGen.Matches(table) && table[8] == bound && table[9] == modGenChildrenMethod;
		}

		[[nodiscard]] bool IsVerifiedBlendTransitionWithBound(const std::uintptr_t* table) const noexcept
		{
			return blendTransition.Matches(table) && table[9] == blendTransitionChildrenMethod;
		}

		[[nodiscard]] bool IsVerifiedStateMachine(const std::uintptr_t* table) const noexcept
		{
			return table && stateMachine.Matches(table);
		}

		[[nodiscard]] bool IsVerifiedKnownNonMachine(const std::uintptr_t* table) const noexcept
		{
			if (IsVerifiedNonMachineLeafBody(table) || IsVerifiedModGen(table) ||
				blendTransition.Matches(table) || MatchSingleChild(table).has_value() ||
				MatchPtrArray(table) != nullptr) return true;
			for (const auto& cls : nonMachineClasses) {
				if (cls.Matches(table)) return true;
			}
			return false;
		}
	};

	[[nodiscard]] const std::uintptr_t* ReadOnlyVtable(std::uintptr_t tableAddress, const REL::Segment& rdata, std::size_t minSlots) noexcept
	{
		if (tableAddress < rdata.address() || tableAddress - rdata.address() >= rdata.size() ||
			rdata.size() - (tableAddress - rdata.address()) < minSlots * sizeof(std::uintptr_t)) return nullptr;
		return reinterpret_cast<const std::uintptr_t*>(tableAddress);
	}

	[[nodiscard]] std::optional<std::uintptr_t> DecodeClassTypeTarget(std::uintptr_t getClass) noexcept
	{
		if (ExecutableBytes(getClass, true) < 5 || *reinterpret_cast<const std::uint8_t*>(getClass) != 0xE9) return {};
		const auto target = DecodeCallRel32(getClass);  // E9 uses the same rel32 encoding.
		const auto* bytes = reinterpret_cast<const std::uint8_t*>(target);
		if (ExecutableBytes(target, true) < 8 || !BytesEqual(bytes, {0x48, 0x8D, 0x05}) || bytes[7] != 0xC3) return {};
		std::int32_t displacement{};
		std::memcpy(&displacement, bytes + 3, sizeof(displacement));
		return static_cast<std::uintptr_t>(static_cast<std::intptr_t>(target + 7) + displacement);
	}

	template <std::size_t kExpectedBytes, std::size_t kMaskedCount>
	[[nodiscard]] bool MatchesMaskedMethod(std::uintptr_t fn, std::uint64_t expectedHash,
		std::array<std::size_t, kMaskedCount> dispOffsets, std::initializer_list<std::size_t> callOffsets) noexcept
	{
		if (ExecutableBytes(fn, true) < kExpectedBytes) return false;
		const auto* bytes = reinterpret_cast<const std::uint8_t*>(fn);
		for (const auto callOff : callOffsets) {
			if (callOff + 5 > kExpectedBytes || bytes[callOff] != 0xE8 ||
				!IsExecutableTextAddress(DecodeCallRel32(fn + callOff))) return false;
		}
		std::array<std::uint8_t, kExpectedBytes> copy{};
		std::memcpy(copy.data(), bytes, kExpectedBytes);
		for (const auto disp : dispOffsets) {
			if (disp + 4 > kExpectedBytes) return false;
			std::memset(copy.data() + disp, 0, 4);
		}
		std::uint64_t hash = 14695981039346656037ULL;
		for (const auto byte : copy) hash = (hash ^ byte) * 1099511628211ULL;
		return hash == expectedHash;
	}

	[[nodiscard]] bool IsVerifiedModGenChildren(std::uintptr_t fn) noexcept
	{
		constexpr std::size_t kExpectedBytes = 243;
		constexpr std::uint64_t kMaskedFnv1a = 0xD156F7DA57BEDD90ULL;
		if (ExecutableBytes(fn, true) < kExpectedBytes) return false;
		const auto* bytes = reinterpret_cast<const std::uint8_t*>(fn);
		// Reverify direct generator (+0x50) and modifier (+0x48) loads plus helper calls inside .text.
		if (!BytesEqual(bytes + 0x5D, {0x48, 0x8B, 0x45, 0x50}) ||
			!BytesEqual(bytes + 0xB2, {0x48, 0x8B, 0x45, 0x48})) return false;
		return MatchesMaskedMethod<kExpectedBytes>(fn, kMaskedFnv1a, std::array<std::size_t, 4>{0x31u, 0x4Cu, 0x86u, 0xA1u},
			{0x4Bu, 0xA0u});
	}

	[[nodiscard]] bool IsVerifiedBlendTransitionChildren(std::uintptr_t fn) noexcept
	{
		if (ExecutableBytes(fn, true) < 9) return false;
		const auto* bytes = reinterpret_cast<const std::uint8_t*>(fn);
		// Native hkbBlendingTransitionEffect::getChildren only adds children when (flags & 1) is set.
		if (!BytesEqual(bytes, {0xF6, 0xC2, 0x01, 0x0F, 0x84})) return false;
		std::int32_t displacement{};
		std::memcpy(&displacement, bytes + 5, sizeof(displacement));
		const auto retAddress = static_cast<std::intptr_t>(fn + 9) + displacement;
		if (retAddress <= 0) return false;
		const auto target = static_cast<std::uintptr_t>(retAddress);
		return ExecutableBytes(target, true) >= 1 && *reinterpret_cast<const std::uint8_t*>(target) == 0xC3;
	}

	LeafMethods BuildVerifiedLeafMethods()
	{
		const auto runtime = REL::Module::get().version();
		if (!TransitionMap::IsVerifiedRuntime({runtime[0], runtime[1], runtime[2], runtime[3]})) return {};
		// Verify shared Havok leaf methods and hkbModifierGenerator/hkbStateMachine
		// layouts against live .rdata/.text bytes before skipping virtual calls.
		const auto rdata = REL::Module::get().segment(REL::Segment::rdata);
		const auto* table = ReadOnlyVtable(RE::VTABLE_hkbClipGenerator[0].address(), rdata, 10);
		if (!table) return {};
		const auto bound = table[8];
		const auto children = table[9];
		if (ExecutableBytes(bound, true) < 6 || ExecutableBytes(children, true) < 3 ||
			!BytesEqual(reinterpret_cast<const std::uint8_t*>(bound), {0xB8, 2, 0, 0, 0, 0xC3}) ||
			!BytesEqual(reinterpret_cast<const std::uint8_t*>(children), {0xC2, 0, 0})) return {};

		LeafMethods result{bound, children};
		const auto smType = reinterpret_cast<std::uintptr_t>(g_stateMachineClass);
		const auto verifyNonMachine = [&](std::uintptr_t vtableAddr, VerifiedClass& out) {
			if (const auto* vt = ReadOnlyVtable(vtableAddr, rdata, 10); vt && vt[8] == bound && vt[9] == children) {
				if (const auto type = DecodeClassTypeTarget(vt[1]); type && *type != smType) {
					out = {vt, vt[1]};
				}
			}
		};
		const auto verifyNonMachineClass = [&](std::uintptr_t vtableAddr, VerifiedClass& out) {
			if (const auto* vt = ReadOnlyVtable(vtableAddr, rdata, 2)) {
				if (const auto type = DecodeClassTypeTarget(vt[1]); type && *type != smType) {
					out = {vt, vt[1]};
				}
			}
		};
		verifyNonMachine(RE::VTABLE_hkbClipGenerator[0].address(), result.clip);
		verifyNonMachine(RE::VTABLE_hkbEvaluateExpressionModifier[0].address(), result.evalExpr);
		verifyNonMachine(RE::VTABLE_BSTweenerModifier[0].address(), result.tweener);
		const std::array extraLeafVtables{
			RE::VTABLE_BSLookAtModifier[0].address(),
			RE::VTABLE_BSLimbIKModifier[0].address(),
			RE::VTABLE_BSIStateManagerModifier[0].address(),
			RE::VTABLE_BSTimerModifier[0].address(),
			RE::VTABLE_BSEventEveryNEventsModifier[0].address(),
			RE::VTABLE_BSEventOnFalseToTrueModifier[0].address(),
			RE::VTABLE_BSInterpValueModifier[0].address(),
			RE::VTABLE_BSPassByTargetTriggerModifier[0].address(),
			RE::VTABLE_hkbReferencePoseGenerator[0].address(),
			RE::VTABLE_BGSGamebryoSequenceGenerator[0].address(),
			RE::VTABLE_BSRagdollContactListenerModifier[0].address()
		};
		for (std::size_t idx = 0; idx < result.extraLeaves.size(); ++idx) {
			verifyNonMachine(extraLeafVtables[idx], result.extraLeaves[idx]);
		}
		const std::array nonMachineVtables{
			RE::VTABLE_hkbManualSelectorGenerator[0].address(),
			RE::VTABLE_hkbBlenderGenerator[0].address(),
			RE::VTABLE_hkbPoseMatchingGenerator[0].address(),
			RE::VTABLE_hkbModifierList[0].address(),
			RE::VTABLE_hkbBehaviorReferenceGenerator[0].address(),
			RE::VTABLE_hkbEventDrivenModifier[0].address(),
			RE::VTABLE_BSiStateTaggingGenerator[0].address(),
			RE::VTABLE_BSBoneSwitchGenerator[0].address(),
			RE::VTABLE_BSCyclicBlendTransitionGenerator[0].address(),
			RE::VTABLE_BSOffsetAnimationGenerator[0].address(),
			RE::VTABLE_BSSynchronizedClipGenerator[0].address()
		};
		for (std::size_t idx = 0; idx < result.nonMachineClasses.size(); ++idx) {
			verifyNonMachineClass(nonMachineVtables[idx], result.nonMachineClasses[idx]);
		}
		if (const auto* activeMod = ReadOnlyVtable(RE::VTABLE_BSIsActiveModifier[0].address(), rdata, 10);
			activeMod && ExecutableBytes(activeMod[1], true) >= 3 &&
			BytesEqual(reinterpret_cast<const std::uint8_t*>(activeMod[1]), {0x33, 0xC0, 0xC3})) {
			result.nullClassMethod = activeMod[1];
		}
		const auto verifySingleChild = [&](std::uintptr_t vtableAddr, bool usesNullClass, bool skipIfNull,
			std::initializer_list<std::uint8_t> slot8Prefix, auto checkSlot9) -> VerifiedNodeWrapper {
			const auto* vt = ReadOnlyVtable(vtableAddr, rdata, 10);
			if (!vt) return {};
			if (usesNullClass) {
				if (!result.nullClassMethod || vt[1] != result.nullClassMethod) return {};
			} else if (const auto type = DecodeClassTypeTarget(vt[1]); !type || *type == smType) {
				return {};
			}
			if (slot8Prefix.size() == 0) {
				if (vt[8] != bound) return {};
			} else if (ExecutableBytes(vt[8], true) < slot8Prefix.size() ||
				!BytesEqual(reinterpret_cast<const std::uint8_t*>(vt[8]), slot8Prefix)) {
				return {};
			}
			return checkSlot9(vt[9]) ? VerifiedNodeWrapper{{vt, vt[1]}, vt[8], vt[9], skipIfNull} : VerifiedNodeWrapper{};
		};
		result.singleChildWrappers[0] = verifySingleChild(RE::VTABLE_hkbModifierWrapper[0].address(), true, false, {},
			[](std::uintptr_t fn) noexcept {
				return MatchesMaskedMethod<114>(fn, 0xf644a15a520f6dc9ULL, std::array<std::size_t, 2>{0x2Fu, 0x4Au}, {0x49u}) &&
					BytesEqual(reinterpret_cast<const std::uint8_t*>(fn) + 0x60, {0x48, 0x8B, 0x46, 0x50});
			});
		result.singleChildWrappers[1] = verifySingleChild(RE::VTABLE_hkbDelayedModifier[0].address(), true, false, {},
			[](std::uintptr_t fn) noexcept {
				return MatchesMaskedMethod<131>(fn, 0x525ff29f3e5b0b95ULL, std::array<std::size_t, 2>{0x40u, 0x5Bu}, {0x5Au}) &&
					BytesEqual(reinterpret_cast<const std::uint8_t*>(fn) + 0x71, {0x48, 0x8B, 0x43, 0x50});
			});
		result.singleChildWrappers[2] = verifySingleChild(RE::VTABLE_hkbEventDrivenModifier[0].address(), false, false, {},
			[](std::uintptr_t fn) noexcept {
				return MatchesMaskedMethod<131>(fn, 0x27e94a4de68a675eULL, std::array<std::size_t, 2>{0x40u, 0x5Bu}, {0x5Au}) &&
					BytesEqual(reinterpret_cast<const std::uint8_t*>(fn) + 0x71, {0x48, 0x8B, 0x43, 0x50});
			});
		result.singleChildWrappers[3] = verifySingleChild(RE::VTABLE_BSiStateTaggingGenerator[0].address(), false, true,
			{0x33, 0xC0, 0x48, 0x39, 0x41, 0x50, 0x0F, 0x95, 0xC0, 0xC3}, [](std::uintptr_t fn) noexcept {
				return MatchesMaskedMethod<130>(fn, 0xb5c0a6f16f327d5dULL, std::array<std::size_t, 2>{0x31u, 0x4Cu}, {0x4Bu}) &&
					BytesEqual(reinterpret_cast<const std::uint8_t*>(fn) + 0x62, {0x48, 0x8B, 0x46, 0x50});
			});
		const auto verifyPtrArray = [&](std::uintptr_t vtableAddr, std::size_t arrayOffset, std::size_t countOffset,
			auto checkSlot8, auto checkSlot9) -> VerifiedPtrArray {
			const auto* vt = ReadOnlyVtable(vtableAddr, rdata, 10);
			if (!vt) return {};
			const auto type = DecodeClassTypeTarget(vt[1]);
			if (!type || *type == smType || !checkSlot8(vt[8]) || !checkSlot9(vt[9])) return {};
			return {{vt, vt[1]}, vt[8], vt[9], arrayOffset, countOffset};
		};
		result.ptrArrayContainers[0] = verifyPtrArray(RE::VTABLE_hkbManualSelectorGenerator[0].address(), 0x48, 0x50,
			[](std::uintptr_t fn) noexcept {
				return MatchesMaskedMethod<14>(fn, 0x6eb8b56b4dba0db4ULL, std::array<std::size_t, 0>{}, {});
			},
			[](std::uintptr_t fn) noexcept {
				return MatchesMaskedMethod<261>(fn, 0x96622af5f2bc751eULL,
					std::array<std::size_t, 4>{47u, 74u, 151u, 174u}, {73u, 173u});
			});
		result.ptrArrayContainers[1] = verifyPtrArray(RE::VTABLE_hkbModifierList[0].address(), 0x50, 0x58,
			[](std::uintptr_t fn) noexcept {
				return MatchesMaskedMethod<18>(fn, 0xf7a425a54bec7020ULL, std::array<std::size_t, 0>{}, {});
			},
			[](std::uintptr_t fn) noexcept {
				return MatchesMaskedMethod<170>(fn, 0xbdcf2979d43c34cfULL,
					std::array<std::size_t, 2>{70u, 93u}, {92u});
			});
		if (const auto* modGen = ReadOnlyVtable(RE::VTABLE_hkbModifierGenerator[0].address(), rdata, 10);
			modGen && modGen[8] == bound && IsVerifiedModGenChildren(modGen[9])) {
			if (const auto mgType = DecodeClassTypeTarget(modGen[1]); mgType && *mgType != smType) {
				result.modGen = {modGen, modGen[1]};
				result.modGenChildrenMethod = modGen[9];
			}
		}
		if (const auto* blend = ReadOnlyVtable(RE::VTABLE_hkbBlendingTransitionEffect[0].address(), rdata, 10);
			blend && blend[8] == bound && IsVerifiedBlendTransitionChildren(blend[9])) {
			if (const auto blendType = DecodeClassTypeTarget(blend[1]); blendType && *blendType != smType) {
				result.blendTransition = {blend, blend[1]};
				result.blendTransitionChildrenMethod = blend[9];
			}
		}
		if (const auto* stateMachine = ReadOnlyVtable(RE::VTABLE_hkbStateMachine[0].address(), rdata, 2)) {
			if (const auto type = DecodeClassTypeTarget(stateMachine[1]); type && *type == smType) {
				result.stateMachine = {stateMachine, stateMachine[1]};
			}
		}
		return result;
	}

	const LeafMethods& VerifiedLeafMethods()
	{
		static const LeafMethods cached = BuildVerifiedLeafMethods();
		return cached;
	}

	bool IsStateMachineWithVtable(RE::hkbNode* node, const std::uintptr_t* vtable,
		const LeafMethods& leaf, std::size_t& verifiedTypes)
	{
		if (!vtable) return false;
		if (leaf.IsVerifiedStateMachine(vtable)) {
			++verifiedTypes;
			return true;
		}
		if (leaf.IsVerifiedKnownNonMachine(vtable)) {
			++verifiedTypes;
			return false;
		}
		return node->GetClassType() == g_stateMachineClass;
	}

	bool IsStateMachine(RE::hkbNode* node, const LeafMethods& leaf, std::size_t& verifiedTypes)
	{
		const auto* vtable = *reinterpret_cast<const std::uintptr_t* const*>(node);
		return IsStateMachineWithVtable(node, vtable, leaf, verifiedTypes);
	}

	class ChildEnumerator
	{
	public:
		ChildEnumerator(std::vector<NodeChildInfo>& scratch, const GraphLifecycle::Analyses::Ticket& ticket) :
			largeChildren(scratch), analysis(ticket) {}

		template <class Visit>
		bool ReadWithVtable(RE::hkbNode* node, const std::uintptr_t* vtable,
			const LeafMethods& leaf, std::size_t& verifiedLeaves, Visit visit)
		{
			if (!vtable || !vtable[8] || !vtable[9]) return false;
			if (const auto skipIfNull = leaf.MatchSingleChild(vtable)) {
				if (!analysis.IsCurrent()) return false;
				RE::hkbNode* child{};
				std::memcpy(&child, reinterpret_cast<const std::byte*>(node) + 0x50, sizeof(child));
				++verifiedLeaves;
				return visit((child || !*skipIfNull) ? 1u : 0u, [child](std::size_t) noexcept { return child; });
			}
			if (const auto* arr = leaf.MatchPtrArray(vtable)) {
				if (!analysis.IsCurrent()) return false;
				const auto* raw = reinterpret_cast<const std::byte*>(node);
				RE::hkbNode* const* data{};
				std::int32_t count{};
				std::memcpy(&data, raw + arr->arrayOffset, sizeof(data));
				std::memcpy(&count, raw + arr->countOffset, sizeof(count));
				if (count < 0 || count > kMaxChildrenPerNode) return false;
				if (count > 0 && !ReadableSpan(reinterpret_cast<std::uintptr_t>(data),
					static_cast<std::size_t>(count) * sizeof(RE::hkbNode*), alignof(RE::hkbNode*))) return false;
				++verifiedLeaves;
				return visit(static_cast<std::size_t>(count), [data](std::size_t idx) noexcept { return data[idx]; });
			}
			if (leaf.children && vtable[9] == leaf.children) {
				++verifiedLeaves;
				return visit(0u, [](std::size_t) noexcept -> RE::hkbNode* { return nullptr; });
			}
			if (leaf.bound && vtable[8] == leaf.bound) {
				if (leaf.IsVerifiedBlendTransitionWithBound(vtable)) {
					++verifiedLeaves;
					return visit(0u, [](std::size_t) noexcept -> RE::hkbNode* { return nullptr; });
				}
				if (leaf.IsVerifiedModGenWithBound(vtable)) {
					if (!analysis.IsCurrent()) return false;
					const auto* raw = reinterpret_cast<const std::byte*>(node);
					RE::hkbNode* fast[2]{};
					std::memcpy(&fast[0], raw + 0x50, sizeof(fast[0]));
					std::memcpy(&fast[1], raw + 0x48, sizeof(fast[1]));
					++verifiedLeaves;
					return visit(fast[1] ? 2u : 1u, [&fast](std::size_t idx) noexcept { return fast[idx]; });
				}
			}
			using GetMaxNumChildren = std::int32_t (*)(RE::hkbNode*, std::int32_t);
			using GetChildren = void (*)(RE::hkbNode*, std::int32_t, NodeChildrenInfo&);
			const auto maxChildren = reinterpret_cast<GetMaxNumChildren>(vtable[8])(node, 0);
			if (!analysis.IsCurrent()) return false;
			if (maxChildren < 0 || maxChildren > kMaxChildrenPerNode) return false;
			// Native Havok (e.g. disabled hkbModifierList across SE 1.5.97 / AE 1.6.1170 / AE 1.7.104)
			// can return maxChildren == 0 while getChildren(node, 0) still emits all children.
			// Always invoke vtable[9] unless it is the verified empty-ret0 leaf routine.

			const std::size_t neededCapacity = static_cast<std::size_t>(maxChildren) + 16;
			if (childCount < neededCapacity) {
				if (largeChildren.size() < neededCapacity) largeChildren.resize(neededCapacity);
				childBuffer = largeChildren.data();
				childCount = largeChildren.size();
				childCapacity = largeChildren.capacity();
			}

			RawHkArray childArr{};
			childArr.data = childBuffer;
			childArr.size = 0;
			childArr.capacityAndFlags = static_cast<std::int32_t>(
				static_cast<std::uint32_t>(childCount) | kDontDeallocateFlag);

			ChildBufferOwner ownership{ childArr, childBuffer, childCapacity * sizeof(NodeChildInfo) };
			NodeChildrenInfo info{};
			info.children = &childArr;
			info.flags = 0;

			if (!analysis.IsCurrent()) return false;
			reinterpret_cast<GetChildren>(vtable[9])(node, 0, info);
			if (childArr.data != childBuffer) ownership.ValidateReplacement();
			if (!analysis.IsCurrent()) return false;

			const auto flags = static_cast<std::uint32_t>(childArr.capacityAndFlags);
			const auto capacity = flags & kArrayCapacityMask;
			if (info.children != &childArr || childArr.size > kMaxChildrenPerNode ||
				!GraphPlan::ValidChildArray(childArr.size, capacity, childArr.data != nullptr) ||
				(childArr.data == childBuffer && (capacity != childCount || !(flags & kDontDeallocateFlag))) ||
				(childArr.data != childBuffer && !ownership.replacement)) return false;
			const auto* entries = childArr.data;
			return visit(static_cast<std::size_t>(childArr.size),
				[entries](std::size_t idx) noexcept { return entries[idx].node; });
		}

	private:
		std::array<NodeChildInfo, 128> localChildren;
		std::vector<NodeChildInfo>& largeChildren;
		const GraphLifecycle::Analyses::Ticket& analysis;
		NodeChildInfo* childBuffer = localChildren.data();
		std::size_t childCount = localChildren.size();
		std::size_t childCapacity = localChildren.size();
	};

	template <bool classifyFirst = true, class Check>
	bool VerifyCachedNode(RE::hkbNode* node, bool expectedMachine, ChildEnumerator& children, const LeafMethods& leaf,
		std::size_t& verifiedLeaves, std::size_t& verifiedTypes, const GraphLifecycle::Analyses::Ticket& analysis, Check check)
	{
		if (!analysis.IsCurrent()) return false;
		const auto* vtable = *reinterpret_cast<const std::uintptr_t* const*>(node);
		const auto matchLinks = [&] {
			return children.ReadWithVtable(node, vtable, leaf, verifiedLeaves, check);
		};
		if constexpr (classifyFirst) {
			return IsStateMachineWithVtable(node, vtable, leaf, verifiedTypes) == expectedMachine &&
				analysis.IsCurrent() && matchLinks();
		} else {
			return matchLinks() && analysis.IsCurrent() &&
				IsStateMachineWithVtable(node, vtable, leaf, verifiedTypes) == expectedMachine;
		}
	}

	struct TraversalClassification
	{
		GraphPlan::StateMachines machines;
		std::size_t classifiedUntil{};
		bool seeded{};

		void SeedPrefix(std::span<const std::uint32_t> prefixMachines, std::size_t confirmedCount, std::uint32_t nodeTotal)
		{
			machines.EnsureNodes(nodeTotal);
			if (seeded) return;
			seeded = true;
			for (const auto ordinal : prefixMachines) {
				if (ordinal >= confirmedCount) break;
				machines.Add(ordinal);
			}
			classifiedUntil = confirmedCount;
		}
	};

	bool CollectReachableNodes(
		RE::hkbNode* root, TraversalBuffers& storage, FlatNodeIndex& visited, std::size_t first, const LeafMethods& leaf,
		GraphPlan::Signature& signature, std::size_t& verifiedLeaves, bool foldEmptyNodes,
		GraphPlan::PreparedCheck& prepared, std::span<const std::uint32_t> prefixMachines,
		TraversalClassification& classification, std::size_t& verifiedTypes, const GraphLifecycle::Analyses::Ticket& analysis)
	{
		auto& nodes = storage.nodes;
		ChildEnumerator children(storage.childScratch, analysis);
		if (nodes.empty() && visited.FindOrAdd(root, nodes) == GraphPlan::noNode) return false;
		std::size_t emptyNodes{};
		const auto flushEmptyNodes = [&] {
			if (!emptyNodes) return;
			if (foldEmptyNodes) signature.AddEmptyNodes(emptyNodes);
			storage.links.RecordEmptyNodes(emptyNodes);
			emptyNodes = 0;
		};
		for (std::size_t i = first; i < nodes.size(); ++i) {
			if (!analysis.IsCurrent()) return false;
			auto* const node = nodes[i];
			const auto* vtable = *reinterpret_cast<const std::uintptr_t* const*>(node);
			bool observedIsMachine{};
			const bool observedByPrepared = prepared.ObserveChecked(i, [&] {
				return IsStateMachineWithVtable(node, vtable, leaf, verifiedTypes);
			}, observedIsMachine);
			if (!analysis.IsCurrent()) return false;
			const bool valid = children.ReadWithVtable(node, vtable, leaf, verifiedLeaves, [&](std::size_t count, auto childAt) {
				if (!count) {
					if (!foldEmptyNodes) signature.Add(0);
					++emptyNodes;
					return true;
				}
				flushEmptyNodes();
				signature.Add(static_cast<std::uint32_t>(count));
				auto saved = storage.links.RecordChildren(count);
				for (std::size_t j = 0; j < count; ++j) {
					const auto child = childAt(j);
					const auto index = child ? visited.FindOrAdd(child, nodes) : GraphPlan::noNode;
					if (child && index == GraphPlan::noNode) return false;
					signature.Add(index);
					if (!saved.empty()) saved[j] = index;
				}
				return true;
			});
			if (!valid) return false;
			if (!prepared.IsMatching() && nodes.size() > kGraphNodeThreshold) {
				if (!classification.seeded) {
					classification.SeedPrefix(prefixMachines, (std::max)(first, prepared.VerifiedPrefix()),
						static_cast<std::uint32_t>(nodes.size()));
				} else {
					classification.machines.EnsureNodes(static_cast<std::uint32_t>(nodes.size()));
				}
				for (; classification.classifiedUntil < i; ++classification.classifiedUntil) {
					if (!analysis.IsCurrent()) return false;
					if (IsStateMachine(nodes[classification.classifiedUntil], leaf, verifiedTypes)) {
						classification.machines.Add(static_cast<std::uint32_t>(classification.classifiedUntil));
					}
				}
				if (classification.classifiedUntil == i) {
					const bool isMachine = observedByPrepared ? observedIsMachine :
						IsStateMachineWithVtable(node, vtable, leaf, verifiedTypes);
					if (isMachine) classification.machines.Add(static_cast<std::uint32_t>(i));
					classification.classifiedUntil = i + 1;
				}
			}
		}
		flushEmptyNodes();
		return analysis.IsCurrent();
	}

	bool ReplayTopology(RE::hkbNode* root, TraversalBuffers& storage, const GraphCache::PreparedPlan& prepared,
		FlatNodeIndex& visited, std::size_t& verified, const LeafMethods& leaf, std::size_t& verifiedLeaves, std::size_t& verifiedTypes,
		const GraphLifecycle::Analyses::Ticket& analysis)
	{
		auto& nodes = storage.nodes;
		const auto ids = prepared.IDs();
		ChildEnumerator children(storage.childScratch, analysis);
		return prepared.payload->links.Replay(root, nodes, [&](RE::hkbNode* child, std::size_t ordinal) {
			return visited.FindOrAdd(child, nodes) == ordinal;
		}, [&](RE::hkbNode* node, std::size_t ordinal, auto check) {
			return VerifyCachedNode(node, ids[ordinal] != kInvalidNodeId, children, leaf,
				verifiedLeaves, verifiedTypes, analysis, check);
		}, &verified);
	}

	[[nodiscard]] bool AccessibleSpan(std::uintptr_t address, std::size_t bytes, std::size_t alignment,
		std::uint32_t allowedPages) noexcept
	{
		if (!address || address % alignment) return false;
		while (bytes) {
			REX::W32::MEMORY_BASIC_INFORMATION info{};
			if (!REX::W32::VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) ||
				info.state != 0x1000u || (info.protect & 0x100u) || !(info.protect & allowedPages)) return false;
			const auto base = reinterpret_cast<std::uintptr_t>(info.baseAddress);
			if (address < base || address - base >= info.regionSize) return false;
			const auto checked = (std::min)(bytes, info.regionSize - (address - base));
			bytes -= checked;
			if (!bytes) return true;
			if (checked > (std::numeric_limits<std::uintptr_t>::max)() - address) return false;
			address += checked;
		}
		return true;
	}

	[[nodiscard]] bool WritableSpan(std::uintptr_t address, std::size_t bytes, std::size_t alignment) noexcept
	{
		constexpr std::uint32_t writablePages = 0x04u | 0x08u | 0x40u | 0x80u;
		return AccessibleSpan(address, bytes, alignment, writablePages);
	}

	[[nodiscard]] bool ReadableSpan(std::uintptr_t address, std::size_t bytes, std::size_t alignment) noexcept
	{
		constexpr std::uint32_t readablePages = 0x02u | 0x04u | 0x08u | 0x20u | 0x40u | 0x80u;
		return AccessibleSpan(address, bytes, alignment, readablePages);
	}

	[[nodiscard]] std::optional<std::size_t> ValidMapCapacity(const hkMapBase& map)
	{
		if (!map.elem) return TransitionMap::ValidHeader(map, 0) ? std::optional<std::size_t>{0} : std::nullopt;
		if (map.hashMod < 0 || map.hashMod >= (1 << 20)) return {};
		const auto capacity = static_cast<std::size_t>(map.hashMod) + 1;
		if (!TransitionMap::ValidHeader(map, capacity) || !WritableSpan(reinterpret_cast<std::uintptr_t>(map.elem),
			capacity * sizeof(TransitionMap::Bucket), alignof(TransitionMap::Bucket))) return {};
		return capacity;
	}

	template <class VisitRange>
	bool VisitAssignedNodes(std::size_t n, const std::vector<std::uint32_t>& stateMachines, VisitRange visit) noexcept
	{
		std::size_t cursor{};
		for (std::size_t sm = 0; sm < stateMachines.size(); ++sm) {
			const auto target = static_cast<std::size_t>(stateMachines[sm]);
			if (target < cursor || target >= n) return false;
			if (!visit(cursor, target, kInvalidNodeId)) return false;
			if (!visit(target, target + 1, static_cast<std::uint16_t>(sm))) return false;
			cursor = target + 1;
		}
		return visit(cursor, n, kInvalidNodeId);
	}

	bool IDsMatch(const RE::hkbBehaviorGraph& graph,
		const std::vector<RE::hkbNode*>& nodes, const std::vector<std::uint32_t>& stateMachines,
		std::span<const std::uint16_t> preparedIds)
	{
		const auto count = static_cast<std::int16_t>(stateMachines.size());
		if (graph.numStaticNodes != count || graph.nextUniqueID != count || graph.uniqueIDPool.size() != 0) return false;
		const auto n = nodes.size();
		const auto* nodePtr = nodes.data();
		if (!preparedIds.empty()) {
			const auto* expected = preparedIds.data();
			for (std::size_t i = 0; i < n; ++i) {
				if (nodePtr[i]->id != expected[i]) return false;
			}
			return true;
		}
		return VisitAssignedNodes(n, stateMachines, [nodePtr](std::size_t begin, std::size_t end, std::uint16_t expected) noexcept {
			for (std::size_t i = begin; i < end; ++i) {
				if (nodePtr[i]->id != expected) return false;
			}
			return true;
		});
	}

	struct ProcessedGraph
	{
		const RE::hkReferencedObject* transitionData{};
		std::vector<RE::hkbNode*> nodes;
		std::shared_ptr<const GraphSlimming::Payload> payload;
		GraphPlan::Shape shape;
		mutable std::atomic_bool persisted{};
		mutable std::atomic_bool topologyPersisted{};

		[[nodiscard]] std::size_t PrivateBytes() const noexcept
		{
			return sizeof(*this) + nodes.capacity() * sizeof(RE::hkbNode*);
		}
	};

	using InstanceCache = InstanceTopology::Cache<const RE::hkbBehaviorGraph*, ProcessedGraph, 64>;
	InstanceCache processedGraphs;
	GraphLifecycle::Analyses graphAnalyses;
	GraphSlimming::Engine optimizer;
	thread_local std::uint64_t nativeInitSequence{};

	// Track only calls through the existing init hook. Native init stays
	// outside the lock, while this plugin's graph commits check this list.
	class NativeInitialization
	{
	public:
		explicit NativeInitialization(RE::hkbBehaviorGraph* graph) : graph(graph)
		{
			InstanceCache::Retired retired;
			std::scoped_lock lock(g_compactionMutex);
			transitionData = graph ? graph->globalTransitionData.get() : nullptr;
			retired = Invalidate(transitionData);
			next = head;
			head = this;
		}

		~NativeInitialization()
		{
			InstanceCache::Retired retired;
			std::scoped_lock lock(g_compactionMutex);
			const auto* current = completed && graph ? graph->globalTransitionData.get() : nullptr;
			if (current && current != transitionData) retired = Invalidate(current);
			auto** entry = &head;
			while (*entry != this) entry = &(*entry)->next;
			*entry = next;
		}

		NativeInitialization(const NativeInitialization&) = delete;
		NativeInitialization& operator=(const NativeInitialization&) = delete;

		void MarkCompleted() noexcept { completed = true; }

		// Hold g_compactionMutex.
		[[nodiscard]] static bool Contains(const RE::hkbBehaviorGraph* graph, const RE::hkReferencedObject* transition = nullptr) noexcept
		{
			for (const auto* initializing = head; initializing; initializing = initializing->next) {
				if (initializing->graph == graph || (transition && initializing->transitionData == transition)) return true;
			}
			return false;
		}

	private:
		// Hold g_compactionMutex. Destruction of the extracted snapshots is deferred to the caller.
		[[nodiscard]] InstanceCache::Retired Invalidate(const RE::hkReferencedObject* transition) const
		{
			if (!graph) return {};
			graphAnalyses.Invalidate(graph, transition);
			return processedGraphs.ExtractIf([&](const RE::hkbBehaviorGraph* cachedGraph, const ProcessedGraph& cached) {
				return cachedGraph == graph || (transition && cached.transitionData == transition);
			});
		}

		static inline NativeInitialization* head{};
		const RE::hkbBehaviorGraph* graph;
		const RE::hkReferencedObject* transitionData{};
		NativeInitialization* next{};
		bool completed{};
	};

	enum class ApplyResult { unchanged, rebuilt, graphChanged, idsInUse, invalidPlan, invalidMap, unexpectedMapCode, rebuildFailed };

	struct CommitMetrics
	{
		std::size_t mapBytesBefore{};
		std::size_t mapBytesAfter{};
		std::size_t idsWritten{};
		GraphPerformance::Duration lockWait{};
		bool mapRebuilt{};
		bool tableReused{};
	};

	struct GraphIdentity
	{
		RE::hkbGenerator* root{};
		const RE::hkReferencedObject* transitionData{};
		const GraphLifecycle::Analyses::Ticket* analysis{};
	};

	[[nodiscard]] bool IDsAreWritable(const RE::hkbBehaviorGraph& graph)
	{
		const auto activeCount = graph.activeNodes ? graph.activeNodes->size() : 0;
		return GraphPlan::CanRewriteIDs(graph.isActive, activeCount, graph.uniqueIDPool.size(),
			graph.numStaticNodes, graph.nextUniqueID);
	}

	[[nodiscard]] bool NativeInsertMatchesReference(const TransitionMap::RuntimeProfile& profile) noexcept
	{
		const auto address = reinterpret_cast<std::uintptr_t>(g_hkMapInsert);
		if (ExecutableBytes(address, true) < profile.insertBytes) return false;
		return TransitionMap::MatchesVerifiedInsert(profile, {reinterpret_cast<const std::uint8_t*>(address), profile.insertBytes});
	}

	ApplyResult ApplyGraphPlan(RE::hkbBehaviorGraph& graph, GraphIdentity identity, const std::vector<RE::hkbNode*>& nodes,
		const std::vector<std::uint32_t>& stateMachines, CommitMetrics& metrics, const ProcessedGraph* instance = nullptr,
		const GraphCache::PreparedPlan* preparation = nullptr)
	{
		if (!identity.analysis->IsCurrent()) return ApplyResult::graphChanged;
		// Prepared tables are immutable and generated from a checked entry in the cache.
		const auto preparedIds = preparation ? preparation->IDs() : std::span<const std::uint16_t>{};
		const bool valid = preparation ?
			&preparation->entry->stateMachines == &stateMachines && preparation->entry->nodes == nodes.size() &&
				preparedIds.size() == nodes.size() :
			GraphPlan::ValidAssignments(nodes.size(), stateMachines);
		if (!valid || nodes.empty() || nodes.front() != identity.root) {
			return ApplyResult::invalidPlan;
		}
		// Traversal and disk I/O stay outside the publication lock.
		const bool measure = GraphSlimming::Options().performanceLogging;
		const auto lockStart = measure ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
		std::scoped_lock lock(g_compactionMutex);
		if (measure) metrics.lockWait = std::chrono::steady_clock::now() - lockStart;
		if (!identity.analysis->IsCurrent() || NativeInitialization::Contains(&graph, identity.transitionData) || graph.isActive ||
			graph.rootGenerator.get() != identity.root || graph.globalTransitionData.get() != identity.transitionData) {
			return ApplyResult::graphChanged;
		}
		if (instance && !processedGraphs.IsCurrent(&graph, instance)) return ApplyResult::graphChanged;
		if (!IDsAreWritable(graph)) return ApplyResult::idsInUse;
		const auto transition = reinterpret_cast<std::uintptr_t>(identity.transitionData);
		if (transition > (std::numeric_limits<std::uintptr_t>::max)() - kGlobalTransitionMapOffset) return ApplyResult::invalidMap;
		const auto mapAddress = transition + kGlobalTransitionMapOffset;
		if (!WritableSpan(mapAddress, sizeof(hkMapBase), alignof(hkMapBase))) return ApplyResult::invalidMap;
		auto& map = *reinterpret_cast<hkMapBase*>(mapAddress);
		const auto buckets = ValidMapCapacity(map);
		if (!buckets) return ApplyResult::invalidMap;
		metrics.mapBytesBefore = metrics.mapBytesAfter = *buckets * sizeof(TransitionMap::Bucket);
		const auto valueAt = [&](std::size_t id) { return reinterpret_cast<std::uintptr_t>(nodes[stateMachines[id]]); };
		const bool hasExpectedCount = (static_cast<std::uint32_t>(map.numElemsAndFlags) & ~kDontDeallocateFlag) == stateMachines.size();
		const auto* mapProfile = g_transitionMapProfile;
		const bool verifiedABI = mapProfile != nullptr;
		const bool reuseWithChangedIds = verifiedABI && GraphSlimming::Options().Optimize();
		// An optimization-enabled rebuild does not need a separate ID scan if the map differs.
		const bool mapMatches = hasExpectedCount && (reuseWithChangedIds || IDsMatch(graph, nodes, stateMachines, preparedIds)) &&
			TransitionMap::Matches(map, *buckets, stateMachines.size(), verifiedABI, valueAt);
		if (mapMatches && (!reuseWithChangedIds || IDsMatch(graph, nodes, stateMachines, preparedIds))) {
			return ApplyResult::unchanged;
		}

		const auto applyNodeIds = [&] {
			const auto n = nodes.size();
			auto* const* nodePtr = nodes.data();
			const auto writeId = [&](RE::hkbNode* node, auto id) {
				if (node->id == id) return;
				node->id = id;
				++metrics.idsWritten;
			};
			if (!preparedIds.empty()) {
				const auto* ids = preparedIds.data();
				for (std::size_t i = 0; i < n; ++i) writeId(nodePtr[i], ids[i]);
				return;
			}
			(void)VisitAssignedNodes(n, stateMachines, [&](std::size_t begin, std::size_t end, std::uint16_t assigned) noexcept {
				for (std::size_t i = begin; i < end; ++i) writeId(nodePtr[i], assigned);
				return true;
			});
		};
		if (mapMatches) {
			metrics.tableReused = true;
			applyNodeIds();
		} else if (mapProfile) {
			if (!NativeInsertMatchesReference(*mapProfile)) return ApplyResult::unexpectedMapCode;
			const auto insert = [](hkMapBase& staged, std::size_t id, std::uintptr_t value) {
				return g_hkMapInsert(&staged, g_heapAllocator, id, value) == 1;
			};
			if (!TransitionMap::Replace(map, *buckets, stateMachines.size(),
				static_cast<RE::hkMemoryAllocator&>(*g_heapAllocator), insert, valueAt)) return ApplyResult::rebuildFailed;
			applyNodeIds();
		} else {
			// A changed map requires a qualified allocator and map layout.
			return ApplyResult::unexpectedMapCode;
		}

		const auto count = static_cast<std::int16_t>(stateMachines.size());
		graph.numStaticNodes = count;
		graph.nextUniqueID = count;
		metrics.mapRebuilt = !mapMatches;
		metrics.mapBytesAfter = map.elem && map.hashMod >= 0 ?
			(static_cast<std::size_t>(map.hashMod) + 1) * sizeof(TransitionMap::Bucket) : 0;
		return ApplyResult::rebuilt;
	}

	bool ReportApplyResult(ApplyResult result, const char* source, const char* name)
	{
		if (result == ApplyResult::invalidPlan) {
			logger::warn("[{}] '{}' has an inconsistent node ID plan. Keeping engine IDs.", source, name);
		} else if (result == ApplyResult::invalidMap) {
			logger::warn("[{}] '{}' has invalid Havok map storage. Skipping compaction.", source, name);
		} else if (result == ApplyResult::rebuildFailed) {
			logger::warn("[{}] '{}' could not prepare the replacement Havok map. Keeping engine IDs.", source, name);
		} else if (result == ApplyResult::unexpectedMapCode) {
			logger::warn("[{}] '{}' cannot use the qualified Havok map writer. Keeping engine IDs.", source, name);
		} else if (result == ApplyResult::idsInUse) {
			logger::warn("[{}] '{}' still has active or allocated node IDs. Keeping engine IDs.", source, name);
		}
		return result == ApplyResult::unchanged || result == ApplyResult::rebuilt;
	}

	const char* CacheWriteLabel(GraphCache::WriteResult result) noexcept
	{
		switch (result) {
		case GraphCache::WriteResult::saved: return "saved";
		case GraphCache::WriteResult::current: return "already-saved";
		case GraphCache::WriteResult::pending: return "pending";
		case GraphCache::WriteResult::failed: return "failed";
		default: return "skipped";
		}
	}

	bool SavedOnDisk(GraphCache::WriteResult result) noexcept
	{
		return result == GraphCache::WriteResult::saved || result == GraphCache::WriteResult::current;
	}

	using GraphPerformance::Outcome;

	template <class... Args>
	void LogGraphDetail(std::format_string<Args...> message, Args&&... args) noexcept
	{
		try {
			const auto time = std::chrono::system_clock::now();
			GraphPerformance::QueueDetail(time, std::format(message, std::forward<Args>(args)...));
		} catch (const std::exception&) {
			// Optional diagnostics must not interfere with graph processing.
		}
	}

	std::optional<Outcome> TryReuseInstance(RE::hkbBehaviorGraph& graph, GraphIdentity identity, const InstanceCache::Snapshot& previous,
		std::vector<NodeChildInfo>& childScratch, const char* source, const char* name)
	{
		if (!identity.analysis->IsCurrent()) return Outcome::changed;
		if (previous->transitionData != identity.transitionData) return {};
		using Clock = std::chrono::steady_clock;
		const auto& options = GraphSlimming::Options();
		const auto initSequence = nativeInitSequence;
		const auto start = options.performanceLogging ? Clock::now() : Clock::time_point{};
		const auto& leaf = VerifiedLeafMethods();
		ChildEnumerator children(childScratch, *identity.analysis);
		std::size_t verifiedLeaves{};
		std::size_t verifiedClipTypes{};
		std::size_t nextMachine{};
		const auto& plan = *previous->payload->plan;
		if (!previous->payload->links.Matches(static_cast<RE::hkbNode*>(identity.root),
			std::span<RE::hkbNode* const>{previous->nodes},
			[&](RE::hkbNode* node, std::size_t ordinal, auto checkLinks) {
				const bool expectedMachine = nextMachine < plan.stateMachines.size() &&
					plan.stateMachines[nextMachine] == ordinal;
				if (!VerifyCachedNode<false>(node, expectedMachine, children, leaf, verifiedLeaves, verifiedClipTypes,
					*identity.analysis, checkLinks)) return false;
				if (expectedMachine) ++nextMachine;
				return true;
			}) || nextMachine != plan.stateMachines.size() || initSequence != nativeInitSequence) return {};

		const auto applyStart = options.performanceLogging ? Clock::now() : Clock::time_point{};
		CommitMetrics commit;
		const auto result = ApplyGraphPlan(graph, identity, previous->nodes, plan.stateMachines, commit, previous.get());
		if (result == ApplyResult::graphChanged) return {};
		if (result == ApplyResult::idsInUse) return Outcome::idsInUse;
		if (!ReportApplyResult(result, source, name)) return Outcome::blocked;

		const auto applyEnd = options.performanceLogging ? Clock::now() : Clock::time_point{};
		// Keep the disk retry behavior even when the process-local record is
		// sufficient to avoid re-deriving the plan.
		const char* cacheWrite = "not-needed";
		if (options.persistentCache && !previous->persisted.load(std::memory_order_relaxed)) {
			const auto lookup = GraphCache::Read(name, previous->shape);
			const bool cacheMatches = lookup.entry && lookup.entry->topology == plan.topology &&
				lookup.entry->nodes == plan.nodes && lookup.entry->stateMachines == plan.stateMachines;
			if (cacheMatches && lookup.persisted) {
				previous->persisted.store(true, std::memory_order_relaxed);
			} else if (!cacheMatches || lookup.retryWrite || lookup.origin == GraphCache::Origin::legacy) {
				const auto write = GraphCache::Write(name, previous->shape, plan);
				cacheWrite = CacheWriteLabel(write);
				if (SavedOnDisk(write)) previous->persisted.store(true, std::memory_order_relaxed);
			}
		}
		if (options.persistentCache && options.adaptivePreloading &&
			!previous->topologyPersisted.load(std::memory_order_relaxed) &&
			GraphCache::QueueTopology(name, previous->shape, previous->payload)) {
			previous->topologyPersisted.store(true, std::memory_order_relaxed);
		}
		if (options.performanceLogging && GraphPerformance::WantsDetail()) {
			const auto analysisUs = std::chrono::duration_cast<std::chrono::microseconds>(applyStart - start).count();
			const auto applyUs = std::chrono::duration_cast<std::chrono::microseconds>(applyEnd - applyStart - commit.lockWait).count();
			LogGraphDetail("[{}] '{}' traversal=instance-fast cache=hit nodes={} optimizedNodes={} stateMachines={} leafCallsSkipped={} "
				"analysis={}us optimize=0us idCommit={}us commitLockWait={}ns cacheWrite={} mapRebuilt={} mapReused={} "
				"mapBytesBefore={} mapBytesAfter={} idsWritten={} nativeObjectsEliminated=0", source, name, plan.nodes, plan.nodes,
				plan.stateMachines.size(), verifiedLeaves * 2 + verifiedClipTypes, analysisUs, applyUs,
				std::chrono::duration_cast<std::chrono::nanoseconds>(commit.lockWait).count(),
				cacheWrite, commit.mapRebuilt, commit.tableReused, commit.mapBytesBefore, commit.mapBytesAfter, commit.idsWritten);
		}
		return Outcome::instance;
	}

	Outcome CompactBehaviorGraphNodeIds(RE::hkbBehaviorGraph* graph, const char* source)
	{
		if (!graph) return Outcome::noGraph;
		const auto& options = GraphSlimming::Options();
		GraphLifecycle::Analyses::Ticket analysis(graphAnalyses, g_compactionMutex);
		GraphIdentity identity;
		bool largeHint;
		{
			std::scoped_lock lock(g_compactionMutex);
			if (NativeInitialization::Contains(graph) || graph->isActive) return Outcome::active;
			identity = {graph->rootGenerator.get(), graph->globalTransitionData.get(), &analysis};
			if (!identity.root || !identity.transitionData) return Outcome::notReady;
			if (!IDsAreWritable(*graph)) return Outcome::idsInUse;
			if (NativeInitialization::Contains(graph, identity.transitionData) ||
				!analysis.TryBegin(graph, identity.transitionData)) return Outcome::analysisBusy;
			largeHint = static_cast<std::uint16_t>(graph->numStaticNodes) >= 4096;
		}
		const auto* transitionData = identity.transitionData;
		auto* root = identity.root;
		const auto graphName = graph->name.c_str();
		const char* name = graphName && *graphName ? graphName : "<unnamed>";
		TraversalLease traversal;
		if (options.instanceFastPath) {
			if (const auto previous = processedGraphs.Find(graph)) {
				if (const auto reused = TryReuseInstance(*graph, identity, previous, traversal.buffers.childScratch, source, name)) return *reused;
				processedGraphs.Invalidate(graph, previous.get());
			}
		}
		{
			std::scoped_lock lock(g_compactionMutex);
			if (!analysis.IsCurrent() || NativeInitialization::Contains(graph, identity.transitionData) || graph->isActive ||
				graph->rootGenerator.get() != root || graph->globalTransitionData.get() != transitionData) return Outcome::changed;
		}
		using Clock = std::chrono::steady_clock;
		const bool measureDetail = options.performanceLogging && GraphPerformance::HasDetailCapacity();
		const auto micros = [measureDetail](auto startTime) {
			return measureDetail ? std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - startTime).count() : 0;
		};
		const auto nowIfMeasuring = [measureDetail] {
			return measureDetail ? Clock::now() : Clock::time_point{};
		};
		const auto start = nowIfMeasuring();
		auto& nodes = traversal.buffers.nodes;
		auto& trace = traversal.buffers.links;
		const bool persistentTopology = options.persistentCache && options.adaptivePreloading;
		const auto startupPlan = persistentTopology ? GraphCache::FindPrepared(name) : nullptr;
		const auto preparedIds = startupPlan ? startupPlan->IDs() : std::span<const std::uint16_t>{};
		const bool hasTopology = startupPlan && startupPlan->payload;
		const auto& leaf = VerifiedLeafMethods();
		GraphPlan::Signature signature;
		std::size_t verifiedLeaves{};
		std::size_t verifiedClipTypes{};
		const auto nodeHint = !preparedIds.empty() ?
			(std::min)(preparedIds.size(), std::size_t{262'144}) :
			(largeHint ? std::size_t{32768} : std::size_t{512});
		nodes.reserve(nodeHint);
		FlatNodeIndex visited(nodeHint * 2, traversal.buffers.buckets);
		std::optional<bool> replay;
		std::size_t replayPrefix{};
		std::size_t verifiedPrefix{};
		TraversalClassification classification;
		if (hasTopology) {
			try {
				replay = ReplayTopology(root, traversal.buffers, *startupPlan, visited, replayPrefix,
					leaf, verifiedLeaves, verifiedClipTypes, analysis);
			} catch (const std::bad_alloc&) {
				// A failed cache allocation still allows the ordinary path.
			}
		}
		if (!analysis.IsCurrent()) return Outcome::changed;
		const bool topologyHit = replay.value_or(false);
		bool startupHit = topologyHit;
		const auto prefixMachines = startupPlan ?
			std::span<const std::uint32_t>{startupPlan->entry->stateMachines} : std::span<const std::uint32_t>{};
		if (!topologyHit) {
			trace.Reset(options.instanceFastPath || persistentTopology);
			// All published pointers came from matching edges, even if a later
			// edge in the same row failed. Keep their first-discovery ordinals.
			if (replayPrefix) startupPlan->payload->links.CopyPrefix(replayPrefix, trace, signature);
			GraphPlan::PreparedCheck startupCheck(startupPlan && !startupPlan->offline ?
				preparedIds : std::span<const std::uint16_t>{}, replayPrefix);
			if (!CollectReachableNodes(root, traversal.buffers, visited, replayPrefix, leaf, signature, verifiedLeaves,
				options.Optimize(), startupCheck, prefixMachines, classification, verifiedClipTypes, analysis)) {
				if (!analysis.IsCurrent()) return Outcome::changed;
				logger::warn("[{}] '{}' could not be traversed completely. Skipping compaction.", source, name);
				return Outcome::blocked;
			}
			verifiedPrefix = (std::max)(replayPrefix, startupCheck.VerifiedPrefix());
			startupHit = startupPlan && startupCheck.Matches(nodes.size(), signature.value, startupPlan->shape.topology);
		}
		if (nodes.size() <= kGraphNodeThreshold) {
			if (startupPlan) {
				{
					std::scoped_lock lock(g_compactionMutex);
					if (!analysis.IsCurrent() || NativeInitialization::Contains(graph, identity.transitionData) || graph->isActive ||
						graph->rootGenerator.get() != root || graph->globalTransitionData.get() != transitionData) return Outcome::changed;
					GraphCache::ResolvePreparedMismatch(name, *startupPlan, GraphCache::PreparedMismatch::differentShape);
				}
				if (options.performanceLogging && GraphPerformance::WantsDetail()) {
					LogGraphDetail("[{}] '{}' startup candidate mismatch, verifiedPrefix={}, differentShape=true, matchedAlternate=false, reusedPreparedIds=false.",
						source, name, replayPrefix);
				}
			}
			return Outcome::belowLimit;
		}
		const auto traversalUs = micros(start);
		const auto nodeCount = nodes.size();

		GraphPlan::Shape shape{};
		GraphCache::Lookup lookup;
		GraphPlan::Entry fresh;
		bool hit = startupHit;
		bool matchedOfflineLinks{};
		std::int64_t classificationUs{}, cacheReadUs{}, validationUs{};
		if (startupHit) {
			shape = startupPlan->shape;
			lookup = {GraphCache::Result::hit, startupPlan->entry, GraphCache::Origin::preloaded, false, !startupPlan->offline};
		} else {
			const auto classificationStart = nowIfMeasuring();
			if (!classification.seeded) {
				classification.SeedPrefix(prefixMachines, verifiedPrefix, static_cast<std::uint32_t>(nodes.size()));
			} else {
				classification.machines.EnsureNodes(static_cast<std::uint32_t>(nodes.size()));
			}
			auto& machines = classification.machines;
			for (auto i = static_cast<std::uint32_t>(classification.classifiedUntil); i < nodes.size(); ++i) {
				if (!analysis.IsCurrent()) return Outcome::changed;
				if (IsStateMachine(nodes[i], leaf, verifiedClipTypes)) machines.Add(i);
			}
			if (machines.Count() > kGraphNodeThreshold) {
				logger::error("[{}] '{}' exceeds the {} state-machine ID limit.", source, name, kGraphNodeThreshold);
				return Outcome::blocked;
			}
			shape = machines.Describe(signature.value);
			classificationUs = micros(classificationStart);
			const auto offlineStart = nowIfMeasuring();
			if (persistentTopology && trace.Complete(nodes.size())) {
				auto offline = GraphCache::FindOffline(name, shape);
				if (offline && machines.Matches(*offline->entry, shape.topology) &&
					trace.SameLinks(offline->payload->links)) {
					lookup = {GraphCache::Result::hit, offline->entry, GraphCache::Origin::preloaded, false, false, std::move(offline)};
					matchedOfflineLinks = true;
					hit = true;
				}
			}
			validationUs = micros(offlineStart);
			if (!hit && options.persistentCache) {
				const auto cacheReadStart = nowIfMeasuring();
				lookup = GraphCache::Read(name, shape);
				cacheReadUs = micros(cacheReadStart);
				const auto validationStart = nowIfMeasuring();
				hit = lookup.entry && machines.Matches(*lookup.entry, shape.topology);
				validationUs += micros(validationStart);
			}
			if (!hit) {
				const auto analysisStart = options.performanceLogging ? Clock::now() : Clock::time_point{};
				fresh = machines.Build(shape.topology);
				fresh.analysisMicros = options.performanceLogging ?
					static_cast<std::uint32_t>(std::min<std::int64_t>(
						std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - analysisStart).count(), 60'000'000)) : 0u;
			}
		}
		const auto* verifiedAlternative = !startupHit && hit ? lookup.prepared.get() : nullptr;
		const bool changedShape = startupPlan && !startupHit &&
			(shape.nodes != startupPlan->shape.nodes || shape.topology != startupPlan->shape.topology ||
				shape.classification != startupPlan->shape.classification);
		// A temporary allocation failure during replay is not a mismatch.
		if (startupPlan && (changedShape || replay == false || (!hasTopology && !startupHit))) {
			{
				std::scoped_lock lock(g_compactionMutex);
				if (!analysis.IsCurrent() || NativeInitialization::Contains(graph, identity.transitionData) || graph->isActive ||
					graph->rootGenerator.get() != root || graph->globalTransitionData.get() != transitionData) return Outcome::changed;
				using GraphCache::PreparedMismatch;
				auto mismatch = PreparedMismatch::plan;
				if (changedShape) mismatch = PreparedMismatch::differentShape;
				else if (replay == false &&
					(startupHit || verifiedAlternative == startupPlan.get() ||
						((hit ? lookup.entry->stateMachines : fresh.stateMachines) == startupPlan->entry->stateMachines))) {
					mismatch = PreparedMismatch::topology;
				}
				GraphCache::ResolvePreparedMismatch(name, *startupPlan, mismatch);
			}
			if (options.performanceLogging && GraphPerformance::WantsDetail()) {
				LogGraphDetail("[{}] '{}' startup candidate mismatch, verifiedPrefix={}, differentShape={}, matchedAlternate={}, reusedPreparedIds={}.",
					source, name, replayPrefix, changedShape, verifiedAlternative != nullptr, startupHit || verifiedAlternative != nullptr);
			}
		}
		const auto* assignment = startupHit ? startupPlan.get() :
			(verifiedAlternative && verifiedAlternative->entry == lookup.entry ? verifiedAlternative : nullptr);
		const auto& plan = hit ? *lookup.entry : fresh;
		const char* cacheState = !options.persistentCache ? "disabled" : (hit ? "hit" : "miss");
		if (!hit && (lookup.entry || lookup.result == GraphCache::Result::invalid)) cacheState = "invalidated";
		if (!hit && lookup.result == GraphCache::Result::unavailable) cacheState = "unavailable";
		const bool legacy = lookup.origin == GraphCache::Origin::legacy;
		const char* cacheSource = "none";
		if (hit) {
			switch (lookup.origin) {
			case GraphCache::Origin::memory: cacheSource = "memory"; break;
			case GraphCache::Origin::disk: cacheSource = "disk"; break;
			case GraphCache::Origin::legacy: cacheSource = "legacy"; break;
			case GraphCache::Origin::preloaded: cacheSource = "preloaded"; break;
			default: break;
			}
		}

		const auto analysisUs = micros(start);
		const auto applyStart = nowIfMeasuring();
		CommitMetrics commit;
		const auto applied = ApplyGraphPlan(*graph, identity, nodes, plan.stateMachines, commit, nullptr, assignment);
		const auto applyUs = measureDetail ?
			std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - applyStart - commit.lockWait).count() : 0;
		if (!ReportApplyResult(applied, source, name)) {
			if (applied == ApplyResult::graphChanged) return Outcome::changed;
			if (applied == ApplyResult::idsInUse) return Outcome::idsInUse;
			return Outcome::blocked;
		}
		const auto cacheWriteStart = nowIfMeasuring();
		auto writeResult = GraphCache::WriteResult::skipped;
		const bool attemptWrite = options.persistentCache &&
			(!hit || legacy || lookup.retryWrite);
		// A confirmed offline plan uses the background combined-topology writer
		// after commit. The standalone plan remains available for retry.
		std::shared_ptr<const GraphPlan::Entry> legacyPlan;
		if (hit && legacy) {
			// The older measurement covered different work. Keep its valid plan,
			// but start the timing baseline anew for this schema.
			auto migrated = plan;
			migrated.analysisMicros = 0;
			legacyPlan = std::make_shared<const GraphPlan::Entry>(std::move(migrated));
			writeResult = GraphCache::Write(name, shape, *legacyPlan);
		} else if (attemptWrite) {
			writeResult = GraphCache::Write(name, shape, plan);
		}
		const auto writeUs = micros(cacheWriteStart);
		const auto machineCount = plan.stateMachines.size();
		const auto planUs = fresh.analysisMicros;
		const auto optimizationStart = nowIfMeasuring();
		GraphSlimming::Preparation prepared;
		bool resident{};
		if (topologyHit || trace.Complete(nodeCount)) {
			try {
				const auto* reusable = topologyHit ? startupPlan.get() : verifiedAlternative;
				if (reusable && reusable->payload &&
					(topologyHit || matchedOfflineLinks || trace.SameLinks(reusable->payload->links))) {
					const auto& payload = reusable->payload;
					const auto bytes = payload->CapacityBytes();
					prepared = {payload, bytes, bytes, true, payload->links.IsPacked()};
				} else {
					std::shared_ptr<const GraphPlan::Entry> verifiedPlan = legacyPlan ? std::move(legacyPlan) : lookup.entry;
					if (!hit) verifiedPlan = std::make_shared<const GraphPlan::Entry>(std::move(fresh));
					prepared = optimizer.Prepare(shape, std::move(trace), std::move(verifiedPlan), options);
				}
				const bool topologyPersisted = persistentTopology && GraphCache::QueueTopology(name, shape, prepared.payload);
				if (prepared.payload && options.instanceFastPath) {
					auto saved = std::make_shared<ProcessedGraph>();
					saved->transitionData = transitionData;
					saved->nodes = std::move(nodes);
					saved->payload = prepared.payload;
					saved->shape = shape;
					saved->persisted.store((hit && lookup.persisted) || SavedOnDisk(writeResult), std::memory_order_relaxed);
					saved->topologyPersisted.store(topologyPersisted, std::memory_order_relaxed);
					const auto bytes = saved->PrivateBytes();
					const InstanceCache::SharedStorage shared{prepared.payload.get(), prepared.bytesAfter};
					InstanceCache::Admission admission;
					{
						std::scoped_lock lock(g_compactionMutex);
						if (analysis.IsCurrent()) admission = processedGraphs.Admit(graph, saved, bytes, shared);
					}
					resident = admission.stored;
				}
			} catch (const std::bad_alloc&) {
				// The already-applied ID plan does not depend on the optional instance snapshot.
			}
		}
		if (options.performanceLogging && GraphPerformance::WantsDetail()) {
			const char* cacheWrite = attemptWrite ? CacheWriteLabel(writeResult) : "not-needed";
			const char* traversalMode = topologyHit ? (startupPlan->offline ? "offline-topology" : "disk-topology") :
				(startupHit ? "preload-fast" : (verifiedAlternative && verifiedAlternative->offline ? "offline-verified" : "full"));
			LogGraphDetail("[{}] '{}' traversal={} cache={} cacheSource={} cacheWrite={} nodes={} optimizedNodes={} "
				"stateMachines={} leafCallsSkipped={} analysis={}us traverse={}us classify={}us readCache={}us "
				"validate={}us rebuildPlan={}us writeCache={}us optimize={}us idCommit={}us commitLockWait={}ns nativeObjectsEliminated=0 "
				"sharedPayloads={} payloadBytesBefore={} payloadBytesAfter={} newPayloadBytes={} packedOrdinals={} "
				"instanceStored={} mapRebuilt={} mapReused={} mapBytesBefore={} mapBytesAfter={} idsWritten={}",
				source, name, traversalMode, cacheState, cacheSource, cacheWrite, nodeCount, nodeCount, machineCount,
				verifiedLeaves * 2 + verifiedClipTypes, analysisUs, traversalUs, classificationUs, cacheReadUs, validationUs,
				planUs, writeUs, micros(optimizationStart), applyUs,
				std::chrono::duration_cast<std::chrono::nanoseconds>(commit.lockWait).count(),
				resident && prepared.shared ? 1 : 0, prepared.bytesBefore,
				prepared.bytesAfter, resident && !prepared.shared ? prepared.bytesAfter : 0, prepared.packed, resident,
				commit.mapRebuilt, commit.tableReused, commit.mapBytesBefore, commit.mapBytesAfter, commit.idsWritten);
		}
		if (topologyHit) return startupPlan->offline ? Outcome::offlineTopology : Outcome::diskTopology;
		if (verifiedAlternative && verifiedAlternative->offline) return Outcome::offlineVerified;
		return startupHit ? Outcome::prepared : Outcome::full;
	}

	Outcome TryCompact(RE::hkbBehaviorGraph* graph, const char* source)
	{
		try {
			return CompactBehaviorGraphNodeIds(graph, source);
		} catch (const std::bad_alloc&) {
			logger::error("[{}] Not enough memory to complete BehaviorNodeIdLimitFix processing.", source);
			return Outcome::blocked;
		} catch (const std::exception& error) {
			logger::error("[{}] Unexpected error during BehaviorNodeIdLimitFix processing ({}).", source, error.what());
			return Outcome::blocked;
		}
	}

	bool Thunk_PreSetupBehaviorGraph(void* a_config, RE::hkbCharacter* a_character, void* a_callback)
	{
		const bool logging = GraphSlimming::Options().performanceLogging;
		GraphPerformance::HookTiming timing(logging);
		const auto outcome = TryCompact(a_character ? a_character->behaviorGraph.get() : nullptr, "BShkbLink");
		timing.BeginNative();
		const auto orig = g_origPreSetup.load(std::memory_order_acquire);
		const bool result = orig ? orig(a_config, a_character, a_callback) : false;
		timing.EndNative();
		if (logging) GraphPerformance::Record(GraphPerformance::Hook::preSetup, outcome, timing.Finish(g_preSetupExternalTarget.load(std::memory_order_relaxed)));
		return result;
	}

	void Thunk_InitNodeIds(RE::hkbBehaviorGraph* a_graph)
	{
		const bool logging = GraphSlimming::Options().performanceLogging;
		GraphPerformance::HookTiming timing(logging);
		++nativeInitSequence;
		{
			NativeInitialization initializing(a_graph);
			timing.BeginNative();
			if (const auto orig = g_origInitNodeIds.load(std::memory_order_acquire)) {
				orig(a_graph);
			}
			timing.EndNative();
			initializing.MarkCompleted();
		}
		const auto outcome = TryCompact(a_graph, "initNodeIds");
		if (logging) GraphPerformance::Record(GraphPerformance::Hook::initNodeIds, outcome, timing.Finish(g_initNodeIdsExternalTarget.load(std::memory_order_relaxed)));
	}
}

namespace Hooks
{
	bool Install()
	{
		static std::atomic_bool s_installed{false};
		if (s_installed.load(std::memory_order_acquire)) {
			return true;
		}

		const auto runtime = REL::Module::get().version();
		const auto* profile = TransitionMap::FindRuntimeProfile({runtime[0], runtime[1], runtime[2], runtime[3]});
		g_transitionMapProfile = profile;
		if (profile) {
			logger::info("Skyrim runtime {} | Havok map rebuild profile selected | Address Library ID {} | guard {} bytes",
				runtime.string("."), profile->insertId, profile->insertBytes);
		} else {
			logger::info("Skyrim runtime {} | Havok map rebuild profile unavailable", runtime.string("."));
		}

		const auto getStateMachineClass = reinterpret_cast<StateMachineStaticClassFn>(
			REL::RelocationID(58262, 58901).address());
		if (!IsLiveExecutableAddress(reinterpret_cast<std::uintptr_t>(getStateMachineClass))) {
			logger::error("hkbStateMachine::staticClass relocation invalid: 0x{:X}.",
				reinterpret_cast<std::uintptr_t>(getStateMachineClass));
			return false;
		}

		g_stateMachineClass = getStateMachineClass();
		if (!g_stateMachineClass || !g_stateMachineClass->name ||
			std::strcmp(g_stateMachineClass->name, "hkbStateMachine") != 0) {
			logger::error("hkbStateMachine::staticClass verification failed (name='{}').",
				(g_stateMachineClass && g_stateMachineClass->name) ? g_stateMachineClass->name : "<null>");
			return false;
		}
		logger::info("Verified hkbStateMachine hkClass at 0x{:X} (name='{}').",
			reinterpret_cast<std::uintptr_t>(g_stateMachineClass), g_stateMachineClass->name);

		g_heapAllocator = RE::hkContainerHeapAllocator::GetSingleton();
		if (!g_heapAllocator) {
			logger::error("Havok heap allocator is unavailable.");
			return false;
		}
		if (profile) {
			const auto address = REL::ID(profile->insertId).address();
			if (!IsLiveExecutableAddress(address)) {
				logger::error("Havok map insert relocation {} is invalid at 0x{:X}.", profile->insertId, address);
				return false;
			}
			g_hkMapInsert = reinterpret_cast<HkMapInsertFn>(address);
		}

		const auto hook1Site = FindPreSetupCallSite();
		if (!hook1Site) {
			return false;
		}

		const auto hook2Site = FindInitNodeIdsCallSite();
		if (!hook2Site) {
			return false;
		}

		auto& trampoline = SKSE::GetTrampoline();
		constexpr std::size_t kRequiredTrampolineBytes = 32;
		if (trampoline.free_size() < kRequiredTrampolineBytes) {
			logger::error("Insufficient SKSE trampoline space: free={}, required={}.",
				trampoline.free_size(), kRequiredTrampolineBytes);
			return false;
		}

		const auto validPredecessor = [&](std::uintptr_t site) -> std::uintptr_t {
			if (ExecutableBytes(site, true) < 5 || *reinterpret_cast<const std::uint8_t*>(site) != 0xE8) return 0;
			const auto target = DecodeCallRel32(site);
			if (!IsLiveExecutableAddress(target) || target == *hook1Site || target == *hook2Site ||
				target == reinterpret_cast<std::uintptr_t>(&Thunk_PreSetupBehaviorGraph) ||
				target == reinterpret_cast<std::uintptr_t>(&Thunk_InitNodeIds)) return 0;
			return target;
		};
		const auto predecessor1 = validPredecessor(*hook1Site);
		const auto predecessor2 = validPredecessor(*hook2Site);
		if (!predecessor1 || !predecessor2 || *hook1Site == *hook2Site || predecessor1 == predecessor2) {
			logger::error("BehaviorNodeIdLimitFix could not validate independent hook predecessors.");
			return false;
		}
		g_preSetupExternalTarget.store(!IsExecutableTextAddress(predecessor1), std::memory_order_relaxed);
		g_initNodeIdsExternalTarget.store(!IsExecutableTextAddress(predecessor2), std::memory_order_relaxed);
		g_origPreSetup.store(reinterpret_cast<PreSetupBehaviorGraphFn>(predecessor1), std::memory_order_release);
		g_origInitNodeIds.store(reinterpret_cast<InitNodeIdsFn>(predecessor2), std::memory_order_release);
		const auto written1 = trampoline.write_call<5>(*hook1Site, Thunk_PreSetupBehaviorGraph);
		const auto written2 = trampoline.write_call<5>(*hook2Site, Thunk_InitNodeIds);
		if (written1 != predecessor1 && IsLiveExecutableAddress(written1)) {
			g_origPreSetup.store(reinterpret_cast<PreSetupBehaviorGraphFn>(written1), std::memory_order_release);
			g_preSetupExternalTarget.store(!IsExecutableTextAddress(written1), std::memory_order_relaxed);
		}
		if (written2 != predecessor2 && IsLiveExecutableAddress(written2)) {
			g_origInitNodeIds.store(reinterpret_cast<InitNodeIdsFn>(written2), std::memory_order_release);
			g_initNodeIdsExternalTarget.store(!IsExecutableTextAddress(written2), std::memory_order_relaxed);
		}
		(void)VerifiedLeafMethods();

		s_installed.store(true, std::memory_order_release);
		logger::info("Installed Hook 1 (BShkbLink_PostNodeIds_PreSetup) at 0x{:X} -> orig 0x{:X}.",
			*hook1Site, reinterpret_cast<std::uintptr_t>(g_origPreSetup.load(std::memory_order_relaxed)));
		logger::info("Installed Hook 2 (hkbBehaviorGraph_InitNodeIds) at 0x{:X} -> orig 0x{:X}.",
			*hook2Site, reinterpret_cast<std::uintptr_t>(g_origInitNodeIds.load(std::memory_order_relaxed)));

		return true;
	}
}
