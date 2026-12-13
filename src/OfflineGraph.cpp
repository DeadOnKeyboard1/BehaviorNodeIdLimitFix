#include "OfflineGraph.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <string_view>

namespace
{
	using Bytes = std::span<const char>;
	using OfflineGraph::Clock;
	using OfflineGraph::Status;
	constexpr auto noNode = GraphPlan::noNode;
	constexpr std::size_t maxNodes = 240'000;
	constexpr std::size_t maxEdges = 550'000;
	constexpr std::size_t maxFixups = 900'000;
	constexpr std::size_t maxReviewedRows = 1'000'000;

	// Compact open-addressed table replacing std::unordered_map for u32 packfile keys.
	// Keys in this packfile parser are byte offsets (< 64 MiB), so noNode is never a valid key.
	template <class Value>
	class FlatMap
	{
	public:
		struct Slot
		{
			std::uint32_t key{noNode};
			Value value{};
		};

		explicit FlatMap(std::size_t expected = 16) { Reserve(expected); }

		void Reserve(std::size_t expected)
		{
			const auto wanted = (std::max)(std::size_t{16}, expected * 2);
			const auto cap = std::bit_ceil(wanted);
			if (cap > slots.size()) Rehash(cap);
		}

		[[nodiscard]] const Value* Find(std::uint32_t key) const noexcept
		{
			const auto mask = slots.size() - 1;
			auto idx = Hash(key) & mask;
			while (slots[idx].key != noNode) {
				if (slots[idx].key == key) return &slots[idx].value;
				idx = (idx + 1) & mask;
			}
			return nullptr;
		}

		std::pair<Value*, bool> Emplace(std::uint32_t key, Value value)
		{
			if ((count + 1) * 2 > slots.size()) Rehash(slots.size() * 2);
			const auto mask = slots.size() - 1;
			auto idx = Hash(key) & mask;
			while (slots[idx].key != noNode) {
				if (slots[idx].key == key) return {&slots[idx].value, false};
				idx = (idx + 1) & mask;
			}
			slots[idx] = {key, std::move(value)};
			++count;
			return {&slots[idx].value, true};
		}

		[[nodiscard]] std::size_t Size() const noexcept { return count; }

	private:
		[[nodiscard]] static std::size_t Hash(std::uint32_t x) noexcept
		{
			x ^= x >> 16;
			x *= 0x85ebca6bu;
			x ^= x >> 13;
			x *= 0xc2b2ae35u;
			x ^= x >> 16;
			return x;
		}

		void Rehash(std::size_t cap)
		{
			std::vector<Slot> grown(cap);
			const auto mask = cap - 1;
			for (auto& item : slots) {
				if (item.key == noNode) continue;
				auto idx = Hash(item.key) & mask;
				while (grown[idx].key != noNode) idx = (idx + 1) & mask;
				grown[idx] = std::move(item);
			}
			slots = std::move(grown);
		}

		std::vector<Slot> slots;
		std::size_t count{};
	};

	template <class T>
	T Value(Bytes data, std::size_t offset)
	{
		if (offset > data.size() || sizeof(T) > data.size() - offset) throw Status::unsupported;
		T value;
		std::memcpy(&value, data.data() + offset, sizeof(T));
		return value;
	}

	std::string_view Text(Bytes data, std::size_t offset)
	{
		if (offset >= data.size()) throw Status::unsupported;
		const auto* start = data.data() + offset;
		const auto* end = static_cast<const char*>(std::memchr(start, 0, (std::min)(data.size() - offset, std::size_t{256})));
		if (!end) throw Status::unsupported;
		return {start, static_cast<std::size_t>(end - start)};
	}

	struct Section
	{
		std::uint32_t start, local, global, object, exports, imports, end;
	};

	Section Header(Bytes file, std::size_t offset, std::size_t fileSize, std::string_view required)
	{
		if (Text(file, offset) != required) throw Status::unsupported;
		const auto section = Value<Section>(file, offset + 20);
		if (section.start < OfflineGraph::packfileHeaderBytes || section.start > fileSize || section.end > fileSize - section.start ||
			section.local > section.global || section.global > section.object || section.object > section.exports ||
			section.exports != section.imports || section.imports != section.end) throw Status::unsupported;
		return section;
	}

	struct Layout
	{
		Section names;
		Section contents;
	};

	Layout ReadLayout(Bytes header, std::size_t fileSize)
	{
		if (header.size() < OfflineGraph::packfileHeaderBytes || fileSize < OfflineGraph::packfileHeaderBytes || fileSize > (64u << 20) ||
			Value<std::uint32_t>(header, 0) != 0x57e0e057 || Value<std::uint32_t>(header, 4) != 0x10c0c010 ||
			Value<std::uint32_t>(header, 12) != 8 || Value<std::uint32_t>(header, 16) != 0x01000108 ||
			Value<std::uint32_t>(header, 20) != 3 || Value<std::uint32_t>(header, 24) != 2 ||
			Value<std::uint32_t>(header, 32) != 0 || Text(header, 40) != "hk_2010.2.0-r1") throw Status::unsupported;
		const auto names = Header(header, 64, fileSize, "__classnames__");
		const auto types = Header(header, 112, fileSize, "__types__");
		const auto contents = Header(header, 160, fileSize, "__data__");
		if (names.local != names.end || types.end || names.start + names.end > types.start || types.start > contents.start ||
			contents.start + contents.end != fileSize) throw Status::unsupported;
		const auto root = Value<std::uint32_t>(header, 28);
		const auto rootClass = Value<std::uint32_t>(header, 36);
		// The root needs its variants pointer and count. Class names follow a signature and tag byte.
		if ((root & 7u) || root > contents.local || contents.local - root < 12 ||
			rootClass < 5 || rootClass >= names.local) throw Status::unsupported;
		if ((contents.exports - contents.object) / 12 <= GraphPlan::nodeThreshold) throw Status::belowLimit;
		return {names, contents};
	}

	enum class Kind : std::uint8_t { unknown, container, graph, stateMachine, state, transitionArray,
		blendingTransitionEffect, generatorTransitionEffect, clip, leaf, selector, modifierGenerator,
		modifierList, blender, blenderChild, modifierWrapper, modifyOnceModifier, stateTagging, boneSwitch,
		boneSwitchChild, cyclicBlend, offsetAnim, syncClip };

	Kind Identify(std::string_view name, std::uint32_t signature)
	{
		// HKX2's Skyrim SE reflection data and the installed version-8 class table
		// identify these layouts independently of the C++ runtime objects, and all
		// member offsets + child rules are verified across SE 1.5.97 / AE 1.6.1170 / AE 1.7.104.
		struct Class { std::string_view name; std::uint32_t signature; Kind kind; };
		constexpr Class supported[]{
			{"hkRootLevelContainer", 0x2772c11e, Kind::container},
			{"hkbBehaviorGraph", 0xb1218f86, Kind::graph},
			{"hkbStateMachine", 0x816c1dcb, Kind::stateMachine},
			{"hkbStateMachineStateInfo", 0x0ed7f9d0, Kind::state},
			{"hkbStateMachineTransitionInfoArray", 0xe397b11e, Kind::transitionArray},
			{"hkbBlendingTransitionEffect", 0xfd8584fe, Kind::blendingTransitionEffect},
			{"hkbGeneratorTransitionEffect", 0x5f771b12, Kind::generatorTransitionEffect},
			{"hkbClipGenerator", 0x333b85b9, Kind::clip},
			{"hkbReferencePoseGenerator", 0x26a5675a, Kind::leaf},
			{"BGSGamebryoSequenceGenerator", 0xc8df2d77, Kind::leaf},
			{"hkbManualSelectorGenerator", 0xd932fab8, Kind::selector},
			{"hkbModifierGenerator", 0x1f81fae6, Kind::modifierGenerator},
			{"hkbModifierList", 0xa4180ca1, Kind::modifierList},
			{"hkbBlenderGenerator", 0x22df7147, Kind::blender},
			{"hkbPoseMatchingGenerator", 0x29e271b4, Kind::blender},
			{"hkbBlenderGeneratorChild", 0xe2b384b0, Kind::blenderChild},
			{"hkbModifierWrapper", 0x3697e044, Kind::modifierWrapper},
			{"hkbDelayedModifier", 0x8e101a7a, Kind::modifierWrapper},
			{"hkbEventDrivenModifier", 0x7ed3f44e, Kind::modifierWrapper},
			{"BSModifyOnceModifier", 0x1e20a97a, Kind::modifyOnceModifier},
			{"BSiStateTaggingGenerator", 0xf0826fc1, Kind::stateTagging},
			{"BSBoneSwitchGenerator", 0xf33d3eea, Kind::boneSwitch},
			{"BSBoneSwitchGeneratorBoneData", 0xc1215be6, Kind::boneSwitchChild},
			{"BSCyclicBlendTransitionGenerator", 0x5119eb06, Kind::cyclicBlend},
			{"BSOffsetAnimationGenerator", 0xb8571122, Kind::offsetAnim},
			{"BSSynchronizedClipGenerator", 0xd83bea64, Kind::syncClip},
			{"BSRagdollContactListenerModifier", 0x8003d8ce, Kind::leaf},
			{"hkbEvaluateExpressionModifier", 0xf900f6be, Kind::leaf},
			{"BSTweenerModifier", 0x0d2d9a04, Kind::leaf},
			{"BSIsActiveModifier", 0xb0fde45a, Kind::leaf},
			{"BSLookAtModifier", 0xd756fc25, Kind::leaf},
			{"BSLimbIKModifier", 0x8ea971e5, Kind::leaf},
			{"BSTimerModifier", 0x531f3292, Kind::leaf},
			{"BSEventEveryNEventsModifier", 0x6030970c, Kind::leaf},
			{"BSEventOnFalseToTrueModifier", 0x81d0777a, Kind::leaf},
			{"BSEventOnDeactivateModifier", 0x1062d993, Kind::leaf},
			{"BSIStateManagerModifier", 0x6cb24f2e, Kind::leaf},
			{"BSInterpValueModifier", 0x29adc802, Kind::leaf},
			{"BSPassByTargetTriggerModifier", 0x703d7b66, Kind::leaf},
			{"BSComputeAddBoneAnimModifier", 0xa67f8c46, Kind::leaf},
			{"BSDecomposeVectorModifier", 0x31f6b8b6, Kind::leaf},
			{"BSDirectAtModifier", 0x19a005c0, Kind::leaf},
			{"BSDistTriggerModifier", 0xb34d2bbd, Kind::leaf},
			{"BSGetTimeStepModifier", 0xbda33bfe, Kind::leaf},
			{"BSSpeedSamplerModifier", 0xd297fda9, Kind::leaf},
			{"hkbAttachmentModifier", 0xcc0aab32, Kind::leaf},
			{"hkbAttributeModifier", 0x1245d97d, Kind::leaf},
			{"hkbCharacterControllerModifier", 0xf675d6fb, Kind::leaf},
			{"hkbCombineTransformsModifier", 0xfd1f0b79, Kind::leaf},
			{"hkbComputeDirectionModifier", 0xdf358bd3, Kind::leaf},
			{"hkbComputeRotationFromAxisAngleModifier", 0x9b3f6936, Kind::leaf},
			{"hkbComputeRotationToTargetModifier", 0x47665f1c, Kind::leaf},
			{"hkbDampingModifier", 0x9a040f03, Kind::leaf},
			{"hkbDetectCloseToGroundModifier", 0x981687b2, Kind::leaf},
			{"hkbEvaluateHandleModifier", 0x79757102, Kind::leaf},
			{"hkbEventsFromRangeModifier", 0xbc561b6e, Kind::leaf},
			{"hkbExtractRagdollPoseModifier", 0x804dcbab, Kind::leaf},
			{"hkbFootIkControlsModifier", 0xe5b6f544, Kind::leaf},
			{"hkbFootIkModifier", 0xed8966c0, Kind::leaf},
			{"hkbGetHandleOnBoneModifier", 0x50c34a17, Kind::leaf},
			{"hkbGetUpModifier", 0x61cb7ac0, Kind::leaf},
			{"hkbGetWorldFromModelModifier", 0x873fc6f7, Kind::leaf},
			{"hkbHandIkControlsModifier", 0x9f0488bb, Kind::leaf},
			{"hkbHandIkModifier", 0xef8bc2f7, Kind::leaf},
			{"hkbKeyframeBonesModifier", 0x95f66629, Kind::leaf},
			{"hkbLookAtModifier", 0x3d28e066, Kind::leaf},
			{"hkbMirrorModifier", 0xa9a271ea, Kind::leaf},
			{"hkbMoveCharacterModifier", 0x8f7492a0, Kind::leaf},
			{"hkbPoweredRagdollControlsModifier", 0x7cb54065, Kind::leaf},
			{"hkbProxyModifier", 0x8a41554f, Kind::leaf},
			{"hkbRigidBodyRagdollControlsModifier", 0xaa87d1eb, Kind::leaf},
			{"hkbRotateCharacterModifier", 0x877ebc0b, Kind::leaf},
			{"hkbSenseHandleModifier", 0x2a064d99, Kind::leaf},
			{"hkbSequence", 0x43182ca3, Kind::leaf},
			{"hkbSetWorldFromModelModifier", 0xafcfa211, Kind::leaf},
			{"hkbTimerModifier", 0x338b4879, Kind::leaf},
			{"hkbTransformVectorModifier", 0xf93e0e24, Kind::leaf},
			{"hkbTwistModifier", 0xb6b76b32, Kind::leaf}
		};
		for (const auto& item : supported) if (item.signature == signature && item.name == name) return item.kind;
		return Kind::unknown;
	}

	struct Array
	{
		std::uint32_t offset;
		std::uint32_t count;
	};

	class Packfile
	{
	public:
		Packfile(Bytes file, const std::atomic_bool& a_stop, Clock::time_point a_deadline) : stop(a_stop), deadline(a_deadline)
		{
			const auto [names, contents] = ReadLayout(file, file.size());
			data = file.subspan(contents.start, contents.local);
			const auto namesData = file.subspan(names.start, names.local);
			FlatMap<Kind> classes(256);
			for (std::size_t pos = 0; pos < namesData.size() && !Padding(namesData.subspan(pos));) {
				const auto signature = Value<std::uint32_t>(namesData, pos);
				if (Value<std::uint8_t>(namesData, pos + 4) != 9 || classes.Size() >= 1024) throw Status::unsupported;
				const auto name = Text(namesData, pos + 5);
				if (name.empty()) throw Status::unsupported;
				(void)classes.Emplace(static_cast<std::uint32_t>(pos + 5), Identify(name, signature));
				pos += 6 + name.size();
			}
			const auto* rootClass = classes.Find(Value<std::uint32_t>(file, 36));
			if (!rootClass || *rootClass != Kind::container) throw Status::unsupported;
			root = Value<std::uint32_t>(file, 28);

			const auto section = file.subspan(contents.start, contents.end);
			const auto localBytes = contents.global - contents.local;
			const auto globalBytes = contents.object - contents.global;
			const auto objectBytes = contents.exports - contents.object;
			objects.Reserve((std::min)(std::size_t{objectBytes} / 12, maxFixups));
			ForTable(section.subspan(contents.object, objectBytes), 12, [&](Bytes row) {
				const auto offset = Value<std::uint32_t>(row, 0);
				const auto* name = classes.Find(Value<std::uint32_t>(row, 8));
				if ((offset & 7) || offset >= data.size() || Value<std::uint32_t>(row, 4) != 0 || !name ||
					!objects.Emplace(offset, *name).second) throw Status::unsupported;
			});
			if (Type(root) != Kind::container) throw Status::unsupported;
			CheckStop();
			pointers.Reserve((std::min)(std::size_t{localBytes} / 8, maxFixups) + (std::min)(std::size_t{globalBytes} / 12, maxFixups));
			ForTable(section.subspan(contents.local, localBytes), 8,
				[&](Bytes row) { AddPointer(Value<std::uint32_t>(row, 0), Value<std::uint32_t>(row, 4)); });
			ForTable(section.subspan(contents.global, globalBytes), 12, [&](Bytes row) {
				if (Value<std::uint32_t>(row, 4) != 2) throw Status::unsupported;
				AddPointer(Value<std::uint32_t>(row, 0), Value<std::uint32_t>(row, 8));
			});
		}

		[[nodiscard]] std::size_t ObjectCount() const noexcept { return objects.Size(); }

		void CheckStop() const
		{
			if (stop.load(std::memory_order_relaxed) ||
				(deadline != (Clock::time_point::max)() && Clock::now() >= deadline)) throw Status::cancelled;
		}

		std::uint32_t RootGraph() const
		{
			const auto variants = Members(root, 24);
			if (variants.count != 1) throw Status::unsupported;
			const auto graph = Pointer(variants.offset + 16);
			if (Type(graph) != Kind::graph) throw Status::unsupported;
			return graph;
		}

		std::string Name(std::uint32_t graph) const
		{
			const auto name = Text(data, Pointer(graph + 0x38));
			if (name.empty() || name == "<unnamed>" || std::ranges::any_of(name, [](unsigned char c) { return c < 32 || c == 127; })) {
				throw Status::unsupported;
			}
			return std::string(name);
		}

		std::uint32_t Generator(std::uint32_t graph) const
		{
			const auto generator = Pointer(graph + 0x80);
			if (generator == noNode) throw Status::unsupported;
			return generator;
		}

		Kind Type(std::uint32_t offset) const
		{
			const auto* item = objects.Find(offset);
			return item ? *item : Kind::unknown;
		}

		void Children(std::uint32_t node, Kind type, std::vector<std::uint32_t>& edges)
		{
			edges.clear();
			switch (type) {
			case Kind::clip:
			case Kind::leaf:
			case Kind::blendingTransitionEffect:
				return;
			case Kind::selector: {
				const auto list = Members(node + 0x48, 8);
				Charge(list.count);
				for (std::uint32_t i = 0; i < list.count; ++i) {
					if ((i & 1023u) == 0) CheckStop();
					edges.push_back(Pointer(list.offset + i * 8));
				}
				return;
			}
			case Kind::modifierGenerator: {
				edges.push_back(Pointer(node + 0x50));
				if (const auto modifier = Pointer(node + 0x48); modifier != noNode) {
					edges.push_back(modifier);
				}
				return;
			}
			case Kind::modifierList: {
				const auto mods = Members(node + 0x50, 8);
				Charge(mods.count);
				for (std::uint32_t i = 0; i < mods.count; ++i) {
					if ((i & 1023u) == 0) CheckStop();
					edges.push_back(Pointer(mods.offset + i * 8));
				}
				return;
			}
			case Kind::blender: {
				const auto children = Members(node + 0x60, 8);
				Charge(children.count);
				for (std::uint32_t i = 0; i < children.count; ++i) {
					if ((i & 1023u) == 0) CheckStop();
					const auto child = Pointer(children.offset + i * 8);
					if (Type(child) != Kind::blenderChild) throw Status::unsupported;
					edges.push_back(Pointer(child + 0x30));
				}
				return;
			}
			case Kind::modifierWrapper:
				edges.push_back(Pointer(node + 0x50));
				return;
			case Kind::modifyOnceModifier:
				if (Value<std::uint8_t>(data, node + 0x42) == 2) throw Status::unsupported;
				if (const auto onActivate = Pointer(node + 0x50); onActivate != noNode) edges.push_back(onActivate);
				if (const auto onDeactivate = Pointer(node + 0x60); onDeactivate != noNode) edges.push_back(onDeactivate);
				return;
			case Kind::stateTagging:
				if (const auto gen = Pointer(node + 0x50); gen != noNode) edges.push_back(gen);
				return;
			case Kind::generatorTransitionEffect:
			case Kind::syncClip:
				if (type == Kind::syncClip && Value<std::uint8_t>(data, node + 0x42) == 2) {
					throw Status::unsupported;
				}
				edges.push_back(Pointer(node + 0x50));
				return;
			case Kind::offsetAnim:
				if (Value<std::uint8_t>(data, node + 0x42) == 2) throw Status::unsupported;
				edges.push_back(Pointer(node + 0x50));
				edges.push_back(Pointer(node + 0x60));
				return;
			case Kind::cyclicBlend:
				if (Pointer(node + 0x90) != noNode || Value<std::int8_t>(data, node + 0xa8) == 2) {
					throw Status::unsupported;
				}
				if (const auto gen = Pointer(node + 0x50); gen != noNode) edges.push_back(gen);
				return;
			case Kind::boneSwitch: {
				if (const auto gen = Pointer(node + 0x50); gen != noNode) edges.push_back(gen);
				const auto children = Members(node + 0x58, 8);
				Charge(children.count);
				for (std::uint32_t i = 0; i < children.count; ++i) {
					if ((i & 1023u) == 0) CheckStop();
					const auto child = Pointer(children.offset + i * 8);
					if (Type(child) != Kind::boneSwitchChild) throw Status::unsupported;
					edges.push_back(Pointer(child + 0x30));
				}
				return;
			}
			case Kind::stateMachine: {
				const auto states = Members(node + 0x90, 8);
				Charge(states.count);
				for (std::uint32_t i = 0; i < states.count; ++i) {
					if ((i & 255u) == 0) CheckStop();
					const auto state = Pointer(states.offset + i * 8);
					if (Type(state) != Kind::state) throw Status::unsupported;
					edges.push_back(Pointer(state + 0x58));
				}
				for (std::uint32_t i = 0; i < states.count; ++i) {
					if ((i & 255u) == 0) CheckStop();
					CollectTransitions(Pointer(Pointer(states.offset + i * 8) + 0x50), edges);
				}
				CollectTransitions(Pointer(node + 0xa0), edges);
				return;
			}
			default:
				break;
			}
			// In particular, a reference generator requires Skyrim's project
			// resolver. Its target cannot be inferred from a filename here.
			throw Status::unsupported;
		}

	private:
		bool Padding(Bytes bytes) const
		{
			while (!bytes.empty()) {
				const auto chunk = bytes.first((std::min)(bytes.size(), std::size_t{4096}));
				const auto* p = chunk.data();
				std::size_t n = chunk.size();
				for (; n >= sizeof(std::uint64_t); n -= sizeof(std::uint64_t), p += sizeof(std::uint64_t)) {
					std::uint64_t word{};
					std::memcpy(&word, p, sizeof(word));
					if (word != ~std::uint64_t{0}) return false;
				}
				for (std::size_t i = 0; i < n; ++i) {
					if (static_cast<unsigned char>(p[i]) != 255) return false;
				}
				bytes = bytes.subspan(chunk.size());
				if (!bytes.empty()) CheckStop();
			}
			return true;
		}

		void ForTable(Bytes dataTable, std::size_t stride, auto consume)
		{
			std::size_t pos{};
			unsigned records{};
			while (dataTable.size() - pos >= stride && Value<std::uint32_t>(dataTable, pos) != noNode) {
				if (records++ >= maxFixups) throw Status::unsupported;
				if ((records & 1023u) == 0) CheckStop();
				consume(dataTable.subspan(pos, stride));
				pos += stride;
			}
			if (!Padding(dataTable.subspan(pos))) throw Status::unsupported;
		}

		void AddPointer(std::uint32_t from, std::uint32_t to)
		{
			if (from > data.size() || data.size() - from < 8 ||
				to >= data.size() || !pointers.Emplace(from, to).second) throw Status::unsupported;
		}

		std::uint32_t Pointer(std::uint32_t at) const
		{
			if (Value<std::uint64_t>(data, at) != 0) throw Status::unsupported;
			const auto* item = pointers.Find(at);
			return item ? *item : noNode;
		}

		Array Members(std::uint32_t at, unsigned stride) const
		{
			const auto count = Value<std::uint32_t>(data, at + 8);
			const auto target = Pointer(at);
			if (count > maxEdges || (count && (target == noNode || (target & 7) || count > (data.size() - target) / stride))) {
				throw Status::unsupported;
			}
			return {target, count};
		}

		void Charge(std::size_t rows)
		{
			if (rows > remainingRows) throw Status::unsupported;
			remainingRows -= rows;
		}

		void CollectTransitions(std::uint32_t target, std::vector<std::uint32_t>& edges)
		{
			if (target == noNode) return;
			if (Type(target) != Kind::transitionArray) throw Status::unsupported;
			const auto transitions = Members(target + 0x10, 0x48);
			Charge(transitions.count);
			for (std::uint32_t i = 0; i < transitions.count; ++i) {
				if ((i & 1023u) == 0) CheckStop();
				const auto effect = Pointer(transitions.offset + i * 0x48 + 0x20);
				if (effect == noNode) continue;
				const auto effectKind = Type(effect);
				// Native hkbStateMachine::getChildren(0) emits transition effects whose getChildren(0)
				// behavior is statically known (empty for blending, +0x50 for generator transitions).
				if (effectKind != Kind::blendingTransitionEffect &&
					effectKind != Kind::generatorTransitionEffect) throw Status::unsupported;
				edges.push_back(effect);
			}
		}

		const std::atomic_bool& stop;
		Clock::time_point deadline;
		Bytes data;
		std::uint32_t root{};
		std::size_t remainingRows{maxReviewedRows};
		FlatMap<std::uint32_t> pointers;
		FlatMap<Kind> objects;
	};
}

namespace OfflineGraph
{
	std::optional<Status> ScreenHeader(std::span<const char> header, std::uint64_t size) noexcept
	{
		try {
			(void)ReadLayout(header, size);
			return std::nullopt;
		} catch (Status status) {
			return status;
		}
	}

	Analysis Analyze(std::span<const char> bytes, const std::atomic_bool& stop, Clock::time_point deadline)
	{
		try {
			if (stop.load(std::memory_order_relaxed) || Clock::now() >= deadline) return {Status::cancelled, {}};
			Packfile file(bytes, stop, deadline);
			const auto graph = file.RootGraph();
			auto name = file.Name(graph);
			const auto root = file.Generator(graph);
			std::vector<std::uint32_t> nodes{root}, edges, stateMachines;
			const auto objectHint = (std::min)(file.ObjectCount(), maxNodes);
			nodes.reserve(objectHint);
			FlatMap<std::uint32_t> ordinals(objectHint);
			(void)ordinals.Emplace(root, 0);
			GraphPlan::Signature topology;
			InstanceTopology::Trace links(true);
			std::size_t edgeCount{};
			std::size_t emptyNodes{};
			const auto flushEmptyNodes = [&] {
				topology.AddEmptyNodes(emptyNodes);
				links.RecordEmptyNodes(emptyNodes);
				emptyNodes = 0;
			};
			for (std::size_t i = 0; i < nodes.size(); ++i) {
				if ((i & 255) == 0) file.CheckStop();
				const auto type = file.Type(nodes[i]);
				if (type == Kind::stateMachine) {
					if (stateMachines.size() == GraphPlan::nodeThreshold) return {};
					stateMachines.push_back(static_cast<std::uint32_t>(i));
				}
				file.Children(nodes[i], type, edges);
				if (edges.empty()) {
					++emptyNodes;
					continue;
				}
				if (emptyNodes) flushEmptyNodes();
				if (edges.size() > maxEdges - edgeCount) return {};
				edgeCount += edges.size();
				topology.Add(static_cast<std::uint32_t>(edges.size()));
				auto row = links.RecordChildren(edges.size());
				if (row.size() != edges.size()) return {};
				for (std::size_t j = 0; j < edges.size(); ++j) {
					if (((j + 1) & 1023u) == 0) file.CheckStop();
					if (edges[j] == noNode) {
						row[j] = noNode;
					} else {
						const auto [position, added] = ordinals.Emplace(edges[j], static_cast<std::uint32_t>(nodes.size()));
						if (added) {
							if (nodes.size() >= maxNodes) return {};
							nodes.push_back(edges[j]);
						}
						row[j] = *position;
					}
					topology.Add(row[j]);
				}
			}
			file.CheckStop();
			if (emptyNodes) flushEmptyNodes();
			if (nodes.size() <= GraphPlan::nodeThreshold) return {Status::belowLimit, {}};
			auto plan = std::make_shared<const GraphPlan::Entry>(GraphPlan::Entry{
				topology.value, static_cast<std::uint32_t>(nodes.size()), 0, std::move(stateMachines)});
			if (!plan->WellFormed() || !links.Complete(nodes.size())) return {};
			(void)links.PackOrdinals();
			if (links.PortableBytes() > InstanceTopology::Trace::maxPortableBytes) return {};
			GraphPlan::Signature classification;
			for (const auto ordinal : plan->stateMachines) classification.Add(ordinal);
			file.CheckStop();
			return {Status::planned, Candidate{std::move(name), {topology.value, classification.value, plan->nodes},
				{std::move(links), std::move(plan)}}};
		} catch (Status status) {
			return {status, {}};
		}
	}
}

