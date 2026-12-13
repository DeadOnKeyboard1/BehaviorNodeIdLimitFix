#include "OfflineGraph.h"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <stdexcept>
#include <cstring>
#include <fstream>
#include <iostream>
#include <vector>

namespace
{
	namespace fs = std::filesystem;
	using OfflineGraph::Status;
	constexpr std::uint32_t stateCount = 32769;
	constexpr std::uint32_t array = 0x320;
	constexpr std::uint32_t graph = 0x60;
	constexpr std::uint32_t machine = 0x1b0;
	constexpr std::size_t headerBytes = 208;
	std::uint32_t unknownClass{};
	std::size_t firstClipClass{};
	unsigned published{};
	unsigned checks{};

	void Require(bool value, const char* message)
	{
		++checks;
		if (!value) throw std::runtime_error(message);
	}

	template <class T>
	void Put(std::vector<char>& data, std::size_t offset, const T& value)
	{
		std::memcpy(data.data() + offset, &value, sizeof(T));
	}

	void Push(std::vector<char>& data, const auto& value)
	{
		const auto start = data.size();
		data.resize(start + sizeof(value));
		Put(data, start, value);
	}

	std::vector<char> Fixture(std::uint32_t count = stateCount)
	{
		const auto stateBase = array + count * 8 + 8;
		const auto clipBase = stateBase + count * 128;
		// Keep a low-node fixture large enough to enter the offline scanner.
		std::vector<char> names, data((std::max)(3u << 20, clipBase + count * 256)), local, global, objects;
		const auto addClass = [&](const char* name, std::uint32_t signature) {
			Push(names, signature);
			names.push_back(9);
			const auto nameAt = static_cast<std::uint32_t>(names.size());
			names.insert(names.end(), name, name + std::strlen(name) + 1);
			return nameAt;
		};
		const auto containerClass = addClass("hkRootLevelContainer", 0x2772c11e);
		const auto graphClass = addClass("hkbBehaviorGraph", 0xb1218f86);
		const auto machineClass = addClass("hkbStateMachine", 0x816c1dcb);
		const auto stateClass = addClass("hkbStateMachineStateInfo", 0x0ed7f9d0);
		const auto clipClass = addClass("hkbClipGenerator", 0x333b85b9);
		unknownClass = addClass("hkbBehaviorReferenceGenerator", 0xfcb5423);
		const auto mark = [&](std::uint32_t offset, std::uint32_t type) {
			Push(objects, offset);
			Push(objects, 0u);
			Push(objects, type);
		};
		const auto pointer = [&](std::uint32_t offset, std::uint32_t value) {
			Push(global, offset);
			Push(global, 2u);
			Push(global, value);
		};
		const auto localPointer = [&](std::uint32_t offset, std::uint32_t value) {
			Push(local, offset);
			Push(local, value);
		};
		mark(0, containerClass);
		localPointer(0, 16);
		Put(data, 8, 1u);
		pointer(32, graph);
		mark(graph, graphClass);
		localPointer(graph + 0x38, 0x190);
		constexpr char logicalName[] = "IndependentExample.hkb";
		std::memcpy(data.data() + 0x190, logicalName, sizeof(logicalName));
		pointer(graph + 0x80, machine);
		mark(machine, machineClass);
		Put(data, machine + 0x98, count);
		localPointer(machine + 0x90, array);
		for (std::uint32_t i = 0; i < count; ++i) {
			const auto state = stateBase + i * 128;
			const auto clip = clipBase + i * 256;
			mark(state, stateClass);
			pointer(array + 8 * i, state);
			pointer(state + 0x58, clip);
		}
		const auto firstClass = objects.size() + 8;
		for (std::uint32_t i = 0; i < count; ++i) mark(clipBase + i * 256, clipClass);
		std::vector<char> file(headerBytes);
		Put(file, 0, 0x57e0e057u);
		Put(file, 4, 0x10c0c010u);
		Put(file, 12, 8u);
		Put(file, 16, 0x01000108u);
		Put(file, 20, 3u);
		Put(file, 24, 2u);
		Put(file, 36, containerClass);
		constexpr char version[] = "hk_2010.2.0-r1";
		std::memcpy(file.data() + 40, version, sizeof(version));
		const auto section = [&](std::size_t offset, const char* tag, const auto& fields) {
			std::memcpy(file.data() + offset, tag, std::strlen(tag));
			for (std::size_t i = 0; i < fields.size(); ++i) Put(file, offset + 20 + i * 4, fields[i]);
		};
		const auto ns = static_cast<std::uint32_t>(names.size());
		const auto start = static_cast<std::uint32_t>(headerBytes) + ns;
		const auto loc = static_cast<std::uint32_t>(data.size());
		const auto glob = loc + static_cast<std::uint32_t>(local.size());
		const auto virt = glob + static_cast<std::uint32_t>(global.size());
		const auto end = virt + static_cast<std::uint32_t>(objects.size());
		section(64, "__classnames__", std::array<std::uint32_t, 7>{headerBytes, ns, ns, ns, ns, ns, ns});
		section(112, "__types__", std::array{start, 0u, 0u, 0u, 0u, 0u, 0u});
		section(160, "__data__", std::array{start, loc, glob, virt, end, end, end});
		file.reserve(start + end);
		for (const auto* segment : {&names, &data, &local, &global, &objects}) file.insert(file.end(), segment->begin(), segment->end());
		if (count == stateCount) firstClipClass = start + virt + firstClass;
		return file;
	}
}

int main()
{
	try {
		std::atomic_bool stop{};
		auto file = Fixture();
		auto expected = OfflineGraph::Analyze(file, stop);
		Require(expected.status == Status::planned && expected.candidate, "A valid standalone packfile produced no offline plan");
		const auto& candidate = *expected.candidate;
		Require(candidate.name == "IndependentExample.hkb" && candidate.shape.nodes == stateCount + 1 &&
			candidate.payload.plan->stateMachines == std::vector<std::uint32_t>{0}, "Incorrect graph identity or state machines");
		GraphPlan::Signature independent;
		independent.Add(stateCount);
		for (unsigned i = 1; i <= stateCount; ++i) independent.Add(i);
		for (unsigned i = 0; i < stateCount; ++i) independent.Add(0);
		Require(candidate.shape.topology == independent.value && candidate.payload.links.IsPacked(),
			"Offline graph ordering differs from the expected live traversal");
		{
			std::vector<char> header(file.begin(), file.begin() + headerBytes);
			Require(!OfflineGraph::ScreenHeader(header, file.size()), "The valid root was rejected by the header screen");
			Put(header, 28, 1u);
			Require(OfflineGraph::ScreenHeader(header, file.size()) == Status::unsupported,
				"The header screen accepted a misaligned root");
			std::uint32_t dataBytes{};
			std::memcpy(&dataBytes, header.data() + 184, sizeof(dataBytes));
			Put(header, 28, dataBytes & ~7u);
			Require(OfflineGraph::ScreenHeader(header, file.size()) == Status::unsupported,
				"The header screen accepted a root without enough room for its variants");
			Put(header, 28, 0u);
			Put(header, 36, 4u);
			Require(OfflineGraph::ScreenHeader(header, file.size()) == Status::unsupported,
				"The header screen accepted a root class inside the class signature");
		}
		{
			std::uint32_t dataStart{};
			std::memcpy(&dataStart, file.data() + 180, sizeof(dataStart));
			const auto firstStateTransitions = dataStart + array + stateCount * 8 + 8 + 0x50;
			Put(file, firstStateTransitions, std::uint64_t{1});
			Require(OfflineGraph::Analyze(file, stop).status == Status::unsupported,
				"A non-null serialized transition pointer reached the offline plan");
			Put(file, firstStateTransitions, std::uint64_t{0});
		}

		const auto root = fs::temp_directory_path() / (L"offline-plan-test-" + std::to_wstring(GetCurrentProcessId()));
		const auto meshes = root / L"meshes";
		const auto sourceFolder = meshes / L"actors/character/behaviors";
		const auto cache = root / L"cache";
		Require(fs::create_directories(sourceFolder), "Could not create test assets");
		const auto source = sourceFolder / L"Example.hkx";
		const auto write = [&] {
			std::ofstream output(source, std::ios::binary);
			output.write(file.data(), static_cast<std::streamsize>(file.size()));
			Require(static_cast<bool>(output), "Fixture could not be written");
		};
		const auto publish = [](OfflineGraph::Candidate&& data) noexcept {
			if (data.shape.nodes != stateCount + 1) return false;
			++published;
			return true;
		};
		const auto prepare = [&] {
			return OfflineGraph::Prepare(meshes, cache, stop, publish, nullptr, 128, true);
		};
		write();
		const auto first = prepare();
		Require(first.checked == 1 && first.built == 1 && first.admitted == 1 && !first.reused &&
			first.sourceBytesRead == file.size(),
			"Cold startup did not bake the graph");
		Require(first.sourceIO.open.samples == 1 && first.sourceIO.fileRead.samples == 1 &&
			first.sourceIO.readCalls > 1 && first.sourceIO.bytes == file.size() && first.sourceDecode.samples == 1,
			"Offline HKX opening, chunk reads and decoding were not counted independently");
		const auto second = prepare();
		Require(second.reused == 1 && !second.built && second.admitted == 1 && published == 2 && second.sourceBytesRead == 0,
			"Restart rebuilt an unchanged graph or lost its plan");
		Require(second.sourceIO.open.samples == 1 && !second.sourceIO.fileRead.samples &&
			!second.sourceIO.bytes && !second.sourceDecode.samples, "A cached plan was counted as an HKX source read or decode");

		const auto cacheFile = fs::directory_iterator(cache)->path();
		{
			std::ofstream broken(cacheFile, std::ios::binary | std::ios::app);
			broken.put('x');
		}
		const auto repaired = prepare();
		Require(repaired.built == 1 && repaired.admitted == 1 && !repaired.reused, "A damaged candidate was not rebuilt");
		{
			std::fstream legacyVersion(cacheFile, std::ios::in | std::ios::out | std::ios::binary);
			constexpr std::uint32_t oldFormat = 0x3142474fu;
			legacyVersion.write(reinterpret_cast<const char*>(&oldFormat), sizeof(oldFormat));
		}
		const auto upgraded = prepare();
		Require(upgraded.built == 1 && upgraded.admitted == 1 && !upgraded.reused,
			"An obsolete offline cache version was not rebuilt automatically");
		const auto originalTime = fs::last_write_time(source);
		Put(file, firstClipClass, unknownClass);
		Require(OfflineGraph::Analyze(file, stop).status == Status::unsupported, "An external reference was assigned local children");
		write();
		fs::last_write_time(source, originalTime);
		const auto changed = prepare();
		Require(changed.unsupported == 1 && !changed.reused && !changed.admitted, "A changed file reused its previous plan");
		const auto skipped = prepare();
		Require(skipped.unsupported == 1 && skipped.reused == 1, "An unchanged unsupported file was reanalyzed");
		Require(OfflineGraph::Analyze(std::span<const char>{file}.first(file.size() - 1), stop).status == Status::unsupported,
			"Truncated packfile was accepted");
		std::vector<char> invalidSections(file.begin(), file.begin() + headerBytes);
		Require(OfflineGraph::Analyze(invalidSections, stop).status == Status::unsupported, "Invalid section range was accepted");

		file = Fixture(12);
		write();
		const auto shortGraph = prepare();
		Require(shortGraph.belowLimit == 1 && shortGraph.sourceBytesRead == OfflineGraph::packfileHeaderBytes && !shortGraph.reused,
			"Below-limit graph performed more than a header read");
		Require(OfflineGraph::Analyze(file, stop).status == Status::belowLimit,
			"Header screen and full analysis disagree about the node limit");
		Put(file, 12, 9u);
		write();
		const auto badHeader = prepare();
		Require(badHeader.unsupported == 1 && badHeader.sourceBytesRead == OfflineGraph::packfileHeaderBytes && !badHeader.reused,
			"Invalid packfile header performed more than a header read");
		Put(file, 12, 8u);
		Put(file, 28, 0xfffffff8u);
		write();
		const auto badRoot = prepare();
		Require(badRoot.unsupported == 1 && badRoot.sourceBytesRead == OfflineGraph::packfileHeaderBytes && !badRoot.reused,
			"An out-of-range root triggered a full packfile read");
		{
			const auto creatures = meshes / L"actors/aaa-creature/behaviors";
			const auto firstPerson = meshes / L"actors/character/_1stperson/behaviors";
			Require(fs::create_directories(creatures) && fs::create_directories(firstPerson), "Could not create priority fixtures");
			std::vector<fs::path> fillers;
			for (unsigned i = 0; i < 36; ++i) {
				const auto path = creatures / (std::to_wstring(i) + L".hkx");
				fs::create_hard_link(source, path);
				fillers.push_back(path);
			}
			const auto playerGraph = firstPerson / L"Player.hkx";
			const auto playable = Fixture();
			{
				std::ofstream output(playerGraph, std::ios::binary);
				output.write(playable.data(), static_cast<std::streamsize>(playable.size()));
				Require(static_cast<bool>(output), "Could not write the first-person graph");
			}
			const auto priorityCache = root / L"priority-cache";
			const auto firstPriority = OfflineGraph::Prepare(meshes, priorityCache, stop, publish, nullptr);
			Require(firstPriority.checked == 38 && firstPriority.built == 1 && firstPriority.admitted == 1 &&
				firstPriority.unsupported == 37 && firstPriority.sourceBytesRead == playable.size() + 37 * OfflineGraph::packfileHeaderBytes,
				"The expanded scan missed first-person or creature candidates");
			const auto capped = OfflineGraph::Prepare(meshes, priorityCache, stop, publish, nullptr, 0);
			Require(capped.checked == firstPriority.checked && capped.notAdmitted == 1 &&
				!capped.admitted && !capped.sourceBytesRead, "A resident plan limit truncated file discovery");
			const auto warmPriority = OfflineGraph::Prepare(meshes, priorityCache, stop, publish, nullptr);
			Require(warmPriority.checked == firstPriority.checked && warmPriority.reused == firstPriority.checked &&
				warmPriority.admitted == 1 && warmPriority.sourceBytesRead == 0,
				"A restart reanalyzed unchanged graphs in the bounded catalog");
			std::vector<fs::path> cacheFiles;
			for (const auto& item : fs::directory_iterator(priorityCache)) cacheFiles.push_back(item.path());
			for (const auto& path : cacheFiles) fs::remove(path);
			fs::remove(priorityCache);
			for (const auto& path : fillers) fs::remove(path);
			fs::remove(creatures);
			fs::remove(creatures.parent_path());
			fs::remove(playerGraph);
			fs::remove(firstPerson);
			fs::remove(firstPerson.parent_path());
		}
		stop.store(true);
		Require(OfflineGraph::Analyze(file, stop).status == Status::cancelled && prepare().interrupted,
			"Cancellation did not stop offline preparation");
		stop.store(false);
		{
			auto cleanPadded = Fixture();
			// Append 19 bytes of 0xFF padding directly inside __data__ objects table and update exports/imports/end section bounds.
			std::uint32_t dataStart{}, endOff{};
			std::memcpy(&dataStart, cleanPadded.data() + 180, sizeof(dataStart));
			std::memcpy(&endOff, cleanPadded.data() + 204, sizeof(endOff));
			constexpr std::uint32_t extraPad = 19;
			cleanPadded.insert(cleanPadded.end(), extraPad, static_cast<char>(0xFF));
			endOff += extraPad;
			for (std::size_t hdrOff : {196u, 200u, 204u}) Put(cleanPadded, hdrOff, endOff);
			Require(OfflineGraph::Analyze(cleanPadded, stop).status == Status::planned,
				"8-byte padding scanner rejected valid unaligned 0xFF trailing padding");
			for (std::size_t i = 0; i < extraPad; ++i) {
				cleanPadded[dataStart + endOff - extraPad + i] = static_cast<char>(0xFE);
				Require(OfflineGraph::Analyze(cleanPadded, stop).status == Status::unsupported,
					"8-byte padding scanner missed non-0xFF corruption at byte offset");
				cleanPadded[dataStart + endOff - extraPad + i] = static_cast<char>(0xFF);
			}
		}
		{
			// Construct a packfile exercising hkbBlenderGenerator, hkbBlenderGeneratorChild,
			// hkbPoseMatchingGenerator, hkbModifierGenerator (with non-null modifier), hkbModifierList,
			// hkbDelayedModifier, BSiStateTaggingGenerator, hkbStateMachineTransitionInfoArray,
			// hkbBlendingTransitionEffect, and verified zero-child leaf modifiers.
			constexpr std::uint32_t leaves = 32768;
			std::vector<char> names, data(0x2000 + leaves * 128), local, global, objects;
			const auto addClass = [&](const char* name, std::uint32_t signature) {
				Push(names, signature);
				names.push_back(9);
				const auto nameAt = static_cast<std::uint32_t>(names.size());
				names.insert(names.end(), name, name + std::strlen(name) + 1);
				return nameAt;
			};
			const auto containerClass = addClass("hkRootLevelContainer", 0x2772c11e);
			const auto graphClass = addClass("hkbBehaviorGraph", 0xb1218f86);
			const auto machineClass = addClass("hkbStateMachine", 0x816c1dcb);
			const auto stateClass = addClass("hkbStateMachineStateInfo", 0x0ed7f9d0);
			const auto transArrClass = addClass("hkbStateMachineTransitionInfoArray", 0xe397b11e);
			const auto blendClass = addClass("hkbBlendingTransitionEffect", 0xfd8584fe);
			const auto genTransClass = addClass("hkbGeneratorTransitionEffect", 0x5f771b12);
			const auto selectorClass = addClass("hkbManualSelectorGenerator", 0xd932fab8);
			const auto blenderClass = addClass("hkbBlenderGenerator", 0x22df7147);
			const auto blenderChildClass = addClass("hkbBlenderGeneratorChild", 0xe2b384b0);
			const auto poseMatchClass = addClass("hkbPoseMatchingGenerator", 0x29e271b4);
			const auto modGenClass = addClass("hkbModifierGenerator", 0x1f81fae6);
			const auto modListClass = addClass("hkbModifierList", 0xa4180ca1);
			const auto delayedModClass = addClass("hkbDelayedModifier", 0x8e101a7a);
			const auto modifyOnceClass = addClass("BSModifyOnceModifier", 0x1e20a97a);
			const auto stateTagClass = addClass("BSiStateTaggingGenerator", 0xf0826fc1);
			const auto boneSwitchClass = addClass("BSBoneSwitchGenerator", 0xf33d3eea);
			const auto boneSwitchChildClass = addClass("BSBoneSwitchGeneratorBoneData", 0xc1215be6);
			const auto cyclicBlendClass = addClass("BSCyclicBlendTransitionGenerator", 0x5119eb06);
			const auto offsetAnimClass = addClass("BSOffsetAnimationGenerator", 0xb8571122);
			const auto syncClipClass = addClass("BSSynchronizedClipGenerator", 0xd83bea64);
			const auto gamebryoSeqClass = addClass("BGSGamebryoSequenceGenerator", 0xc8df2d77);
			const auto ragdollContactClass = addClass("BSRagdollContactListenerModifier", 0x8003d8ce);
			const auto clipClass = addClass("hkbClipGenerator", 0x333b85b9);
			const auto isActiveClass = addClass("BSIsActiveModifier", 0xb0fde45a);
			const auto tweenerClass = addClass("BSTweenerModifier", 0x0d2d9a04);
			const auto sequenceClass = addClass("hkbSequence", 0x43182ca3);

			const auto mark = [&](std::uint32_t offset, std::uint32_t type) {
				Push(objects, offset);
				Push(objects, 0u);
				Push(objects, type);
			};
			const auto gptr = [&](std::uint32_t at, std::uint32_t to) {
				Push(global, at);
				Push(global, 2u);
				Push(global, to);
			};
			const auto lptr = [&](std::uint32_t at, std::uint32_t to) {
				Push(local, at);
				Push(local, to);
			};

			// Offsets in __data__
			constexpr std::uint32_t variantsOff = 0x10;
			constexpr std::uint32_t graphOff = 0x40;
			constexpr std::uint32_t nameOff = 0x140;
			constexpr std::uint32_t smOff = 0x180;
			constexpr std::uint32_t smStatesArr = 0x260;
			constexpr std::uint32_t state0Off = 0x270;
			constexpr std::uint32_t blenderOff = 0x300;
			constexpr std::uint32_t blenderChildrenArr = 0x3C0;
			constexpr std::uint32_t bc0Off = 0x3E0;
			constexpr std::uint32_t bc1Off = 0x430;
			constexpr std::uint32_t poseOff = 0x480;
			constexpr std::uint32_t poseChildrenArr = 0x550;
			constexpr std::uint32_t bc2Off = 0x560;
			constexpr std::uint32_t modGenOff = 0x5B0;
			constexpr std::uint32_t modListOff = 0x620;
			constexpr std::uint32_t modListArr = 0x6A0;
			constexpr std::uint32_t delayedOff = 0x6C0;
			constexpr std::uint32_t stateTagOff = 0x740;
			constexpr std::uint32_t selOff = 0x7C0;
			constexpr std::uint32_t tweenerOff = 0x840;
			constexpr std::uint32_t state1Off = 0x8A0;
			constexpr std::uint32_t subSmOff = 0x920;
			constexpr std::uint32_t subSmStatesArr = 0x9E0;
			constexpr std::uint32_t subState0Off = 0xA00;
			constexpr std::uint32_t transArr0Off = 0xA80;
			constexpr std::uint32_t transItems0Arr = 0xAB0;
			constexpr std::uint32_t wildcardArrOff = 0xB40;
			constexpr std::uint32_t wildcardItemsArr = 0xB70;
			constexpr std::uint32_t blend0Off = 0xC00;
			constexpr std::uint32_t blend1Off = 0xC40;
			constexpr std::uint32_t subLeafOff = 0xC80;
			constexpr std::uint32_t genTransOff = 0xCC0;
			constexpr std::uint32_t gamebryoSeqOff = 0xD50;
			constexpr std::uint32_t boneSwitchOff = 0xDC0;
			constexpr std::uint32_t bsChildrenArr = 0xE30;
			constexpr std::uint32_t bsChild0Off = 0xE40;
			constexpr std::uint32_t cyclicBlendOff = 0xE80;
			constexpr std::uint32_t offsetAnimOff = 0xF30;
			constexpr std::uint32_t syncClipOff = 0xFE0;
			constexpr std::uint32_t syncTargetClipOff = 0x1110;
			constexpr std::uint32_t ragdollModOff = 0x1150;
			constexpr std::uint32_t modifyOnceOff = 0x1200;
			constexpr std::uint32_t modifyOnceLeafOff = 0x1280;
			constexpr std::uint32_t sequenceOff = 0x1300;
			constexpr std::uint32_t leafArr = 0x1500;
			const auto leafBase = (leafArr + leaves * 8 + 15u) & ~7u;

			mark(0, containerClass);
			lptr(0, variantsOff);
			Put(data, 8, 1u);
			gptr(variantsOff + 16, graphOff);

			mark(graphOff, graphClass);
			lptr(graphOff + 0x38, nameOff);
			constexpr char extName[] = "ExtendedContainers.hkb";
			std::memcpy(data.data() + nameOff, extName, sizeof(extName));
			gptr(graphOff + 0x80, smOff);

			// Root SM -> 2 states [state0 -> blenderOff (+trans blend0Off), state1 -> subSmOff], wildcard -> blend1Off
			mark(smOff, machineClass);
			Put(data, smOff + 0x98, 2u);
			lptr(smOff + 0x90, smStatesArr);
			gptr(smOff + 0xa0, wildcardArrOff);
			mark(state0Off, stateClass);
			gptr(smStatesArr, state0Off);
			gptr(state0Off + 0x50, transArr0Off);
			gptr(state0Off + 0x58, blenderOff);
			mark(state1Off, stateClass);
			gptr(smStatesArr + 8, state1Off);
			gptr(state1Off + 0x58, subSmOff);

			// Sub-SM -> 1 state -> subLeafOff
			mark(subSmOff, machineClass);
			Put(data, subSmOff + 0x98, 1u);
			lptr(subSmOff + 0x90, subSmStatesArr);
			mark(subState0Off, stateClass);
			gptr(subSmStatesArr, subState0Off);
			gptr(subState0Off + 0x58, subLeafOff);
			mark(subLeafOff, tweenerClass);

			// State0 transition info array (null effect, then blend0Off) & wildcard transitions (blend1Off, genTransOff -> gamebryoSeqOff)
			mark(transArr0Off, transArrClass);
			lptr(transArr0Off + 0x10, transItems0Arr);
			Put(data, transArr0Off + 0x18, 2u);
			mark(blend0Off, blendClass);
			gptr(transItems0Arr + 0x48 + 0x20, blend0Off);
			mark(wildcardArrOff, transArrClass);
			lptr(wildcardArrOff + 0x10, wildcardItemsArr);
			Put(data, wildcardArrOff + 0x18, 2u);
			mark(blend1Off, blendClass);
			gptr(wildcardItemsArr + 0x20, blend1Off);
			mark(genTransOff, genTransClass);
			gptr(wildcardItemsArr + 0x48 + 0x20, genTransOff);
			gptr(genTransOff + 0x50, gamebryoSeqOff);
			mark(gamebryoSeqOff, gamebryoSeqClass);

			// Blender -> [bc0 -> poseMatch, bc1 -> modGen]
			mark(blenderOff, blenderClass);
			Put(data, blenderOff + 0x68, 2u);
			lptr(blenderOff + 0x60, blenderChildrenArr);
			mark(bc0Off, blenderChildClass);
			mark(bc1Off, blenderChildClass);
			gptr(blenderChildrenArr, bc0Off);
			gptr(blenderChildrenArr + 8, bc1Off);
			gptr(bc0Off + 0x30, poseOff);
			gptr(bc1Off + 0x30, modGenOff);

			// PoseMatching -> [bc2 -> stateTag]
			mark(poseOff, poseMatchClass);
			Put(data, poseOff + 0x68, 1u);
			lptr(poseOff + 0x60, poseChildrenArr);
			mark(bc2Off, blenderChildClass);
			gptr(poseChildrenArr, bc2Off);
			gptr(bc2Off + 0x30, stateTagOff);

			// StateTagging -> BoneSwitch -> [default: cyclicBlend -> syncClip -> clip, child0: offsetAnim -> (ragdollMod, null)]
			mark(stateTagOff, stateTagClass);
			gptr(stateTagOff + 0x50, boneSwitchOff);
			mark(boneSwitchOff, boneSwitchClass);
			gptr(boneSwitchOff + 0x50, cyclicBlendOff);
			lptr(boneSwitchOff + 0x58, bsChildrenArr);
			Put(data, boneSwitchOff + 0x60, 1u);
			mark(bsChild0Off, boneSwitchChildClass);
			gptr(bsChildrenArr, bsChild0Off);
			gptr(bsChild0Off + 0x30, offsetAnimOff);
			mark(cyclicBlendOff, cyclicBlendClass);
			gptr(cyclicBlendOff + 0x50, syncClipOff);
			mark(syncClipOff, syncClipClass);
			gptr(syncClipOff + 0x50, syncTargetClipOff);
			mark(syncTargetClipOff, clipClass);
			mark(offsetAnimOff, offsetAnimClass);
			gptr(offsetAnimOff + 0x50, ragdollModOff);
			mark(ragdollModOff, ragdollContactClass);

			// ModifierGenerator -> generator(+0x50 = selector), modifier(+0x48 = modList)
			mark(modGenOff, modGenClass);
			gptr(modGenOff + 0x50, selOff);
			gptr(modGenOff + 0x48, modListOff);

			// ModifierList -> [delayedMod, modifyOnce(+0x50=null, +0x60=modifyOnceLeaf), tweener, sequence]
			mark(modListOff, modListClass);
			Put(data, modListOff + 0x58, 4u);
			lptr(modListOff + 0x50, modListArr);
			mark(delayedOff, delayedModClass);
			gptr(modListArr, delayedOff);
			mark(modifyOnceOff, modifyOnceClass);
			gptr(modListArr + 8, modifyOnceOff);
			gptr(modifyOnceOff + 0x60, modifyOnceLeafOff);
			mark(modifyOnceLeafOff, tweenerClass);
			gptr(modListArr + 16, tweenerOff);
			mark(tweenerOff, tweenerClass);
			gptr(modListArr + 24, sequenceOff);
			mark(sequenceOff, sequenceClass);
			// DelayedMod(+0x50 = null -> pushes 1 null edge)

			// Selector -> 32768 mixed clip / BSIsActiveModifier leaves
			mark(selOff, selectorClass);
			Put(data, selOff + 0x50, leaves);
			lptr(selOff + 0x48, leafArr);
			if (leafBase + leaves * 0x40 > data.size()) data.resize(leafBase + leaves * 0x40);
			for (std::uint32_t i = 0; i < leaves; ++i) {
				const auto nodeOff = leafBase + i * 0x40;
				mark(nodeOff, (i & 1u) ? isActiveClass : clipClass);
				gptr(leafArr + i * 8, nodeOff);
			}

			std::vector<char> extFile(headerBytes);
			Put(extFile, 0, 0x57e0e057u);
			Put(extFile, 4, 0x10c0c010u);
			Put(extFile, 12, 8u);
			Put(extFile, 16, 0x01000108u);
			Put(extFile, 20, 3u);
			Put(extFile, 24, 2u);
			Put(extFile, 36, containerClass);
			constexpr char version[] = "hk_2010.2.0-r1";
			std::memcpy(extFile.data() + 40, version, sizeof(version));
			const auto sec = [&](std::size_t off, const char* tag, const auto& fields) {
				std::memcpy(extFile.data() + off, tag, std::strlen(tag));
				for (std::size_t i = 0; i < fields.size(); ++i) Put(extFile, off + 20 + i * 4, fields[i]);
			};
			const auto ns = static_cast<std::uint32_t>(names.size());
			const auto start = static_cast<std::uint32_t>(headerBytes) + ns;
			const auto loc = static_cast<std::uint32_t>(data.size());
			const auto glob = loc + static_cast<std::uint32_t>(local.size());
			const auto virt = glob + static_cast<std::uint32_t>(global.size());
			const auto end = virt + static_cast<std::uint32_t>(objects.size());
			sec(64, "__classnames__", std::array<std::uint32_t, 7>{headerBytes, ns, ns, ns, ns, ns, ns});
			sec(112, "__types__", std::array{start, 0u, 0u, 0u, 0u, 0u, 0u});
			sec(160, "__data__", std::array{start, loc, glob, virt, end, end, end});
			extFile.reserve(start + end);
			for (const auto* seg : {&names, &data, &local, &global, &objects}) extFile.insert(extFile.end(), seg->begin(), seg->end());

			const auto extRes = OfflineGraph::Analyze(extFile, stop);
			// Reachable nodes: sm(1) + blender(1) + subSm(1) + blend0/blend1/genTrans(3) + poseMatch(1) + modGen(1) +
			// subLeaf(1) + gamebryoSeq(1) + stateTag(1) + sel(1) + modList(1) + boneSwitch(1) + delayed(1) + modifyOnce(1) +
			// tweener(1) + sequence(1) + cyclicBlend(1) + offsetAnim(1) + syncClip(1) + ragdollMod(1) + modifyOnceLeaf(1) +
			// syncClipTarget(1) + leaves(32768) = 32792
			// Crucially, stateMachines == {0, 2} verifies all state->generator children precede transition effects.
			Require(extRes.status == Status::planned && extRes.candidate &&
				extRes.candidate->name == "ExtendedContainers.hkb" &&
				extRes.candidate->shape.nodes == 24 + leaves &&
				extRes.candidate->payload.plan->stateMachines == (std::vector<std::uint32_t>{0, 2}),
				"Extended Havok container/modifier/blending-transition offline graph traversal failed");

			const auto setObjectClass = [&](std::uint32_t targetObjOff, std::uint32_t newClass) {
				for (std::size_t off = start + virt; off + 12 <= start + end; off += 12) {
					std::uint32_t objOff{};
					std::memcpy(&objOff, extFile.data() + off, 4);
					if (objOff == targetObjOff) {
						std::uint32_t oldClass{};
						std::memcpy(&oldClass, extFile.data() + off + 8, 4);
						Put(extFile, off + 8, newClass);
						return oldClass;
					}
				}
				Require(false, "Object offset missing from __data__ object table");
				return 0u;
			};

			// Corrupt transition effect class & transition array class -> must reject as unsupported.
			const auto origBlendClass = setObjectClass(blend0Off, tweenerClass);
			Require(OfflineGraph::Analyze(extFile, stop).status == Status::unsupported,
				"Offline parser accepted non-blending transition effect");
			(void)setObjectClass(blend0Off, origBlendClass);

			const auto origTransClass = setObjectClass(transArr0Off, clipClass);
			Require(OfflineGraph::Analyze(extFile, stop).status == Status::unsupported,
				"Offline parser accepted invalid transition info array class");
			(void)setObjectClass(transArr0Off, origTransClass);

			const auto origBoneChildClass = setObjectClass(bsChild0Off, clipClass);
			Require(OfflineGraph::Analyze(extFile, stop).status == Status::unsupported,
				"Offline parser accepted invalid BSBoneSwitchGeneratorBoneData class");
			(void)setObjectClass(bsChild0Off, origBoneChildClass);

			for (const std::size_t cloneOff :
				{start + syncClipOff + 0x42, start + offsetAnimOff + 0x42, start + modifyOnceOff + 0x42, start + cyclicBlendOff + 0xa8}) {
				extFile[cloneOff] = 2;
				Require(OfflineGraph::Analyze(extFile, stop).status == Status::unsupported,
					"Offline parser accepted runtime cloneState/crossBlend state in packfile");
				extFile[cloneOff] = 0;
			}
			extFile[start + cyclicBlendOff + 0x90] = 1;
			Require(OfflineGraph::Analyze(extFile, stop).status == Status::unsupported,
				"Offline parser accepted non-null runtime transition blender in BSCyclicBlendTransitionGenerator");
			extFile[start + cyclicBlendOff + 0x90] = 0;

			// Corrupt blender child entry class to clipClass -> must reject as unsupported instead of reading invalid offset.
			(void)setObjectClass(bc2Off, clipClass);
			Require(OfflineGraph::Analyze(extFile, stop).status == Status::unsupported,
				"Offline parser accepted non-hkbBlenderGeneratorChild in blender children array");
		}
		fs::remove(cacheFile);
		fs::remove(cache);
		fs::remove(source);
		for (auto path = sourceFolder; path != root; path = path.parent_path()) fs::remove(path);
		fs::remove(root);
		std::cout << checks << " offline graph checks passed\n";
		return 0;
	} catch (const std::exception& error) {
		std::cerr << error.what() << '\n';
		return 1;
	}
}

