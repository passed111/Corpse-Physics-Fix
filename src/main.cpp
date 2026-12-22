#include "F4SE/F4SE.h"
#include "RE/Fallout.h"

#include <REX/REX.h>

#include <atomic>
#include <string>

#include <intrin.h>
#include <Windows.h>

#ifdef ERROR
#undef ERROR
#endif

#define DYING_DIAG 0

namespace
{
	constexpr std::uint64_t kKillImplSlot = 0x117;
#if DYING_DIAG
	constexpr std::uint64_t kFixRagdollSlot = 0x0D3;
#endif

	constexpr bool kForceRagdollInstant = false;

	REL::Relocation<void (*)(RE::Actor*, RE::Actor*, float, bool, bool)> g_origKillImpl;
#if DYING_DIAG
	REL::Relocation<void (*)(RE::Actor*)>                                 g_origFixRagdoll;
	std::uint32_t g_seq = 0;
#endif

	inline RE::AIProcess* GetProcess(RE::Actor* a_actor)
	{
		return a_actor->currentProcess;
	}

#if DYING_DIAG
	struct Snapshot
	{
		std::uint32_t formID;
		std::uint32_t baseID;
		std::uint32_t raceID;
		std::uint32_t raceFlags;
		std::uint32_t boolFlags;
		std::uint32_t lifeState;
		std::uint32_t inSyncAnim;
		std::uint32_t knockState;
		std::uint32_t niFlags;
		bool          isDead;
		bool          killQueued;
		bool          hasRagdollExtra;
		bool          scriptDeferredKill;
		std::uint32_t deferredKill;
		float         deferredKillTimer;
		float         health;
		void*         p3d;
		void*         charController;
		void*         ccSystem;
		void*         ccWorld;
	};

	void TakeSnapshot(RE::Actor* a_actor, Snapshot* a_out)
	{
		*a_out = Snapshot{};
		if (!a_actor) return;

		a_out->formID = a_actor->GetFormID();
		if (auto* npc = a_actor->GetNPC()) {
			a_out->baseID = npc->GetFormID();
		}
		a_out->boolFlags = static_cast<std::uint32_t>(a_actor->boolFlags.get());
		a_out->lifeState = a_actor->lifeState;
		a_out->inSyncAnim = a_actor->inSyncAnim;
		a_out->knockState = a_actor->knockState;
		a_out->niFlags = a_actor->niFlags.flags;

		__try {
			a_out->isDead = a_actor->IsDead(false);
			if (const auto* av = RE::ActorValue::GetSingleton(); av && av->health) {
				a_out->health = a_actor->GetActorValue(*av->health);
			}
			if (auto* raceForm = a_actor->race) {
				a_out->raceID = raceForm->GetFormID();
				a_out->raceFlags = static_cast<std::uint32_t>(raceForm->data.flags);
			}
			if (a_actor->extraList) {
				auto* extra = a_actor->extraList.get();
				a_out->hasRagdollExtra = extra && extra->HasType(RE::EXTRA_DATA_TYPE::kRagdollData);
			}
			if (a_actor->currentProcess && a_actor->currentProcess->middleHigh) {
				auto* mh = a_actor->currentProcess->middleHigh;
				a_out->killQueued = mh->killQueued;
				a_out->deferredKill = mh->deferredKill;
				a_out->scriptDeferredKill = mh->scriptDeferredKill;
				a_out->deferredKillTimer = mh->deferredKillTimer;
				if (auto* cc = mh->charController.get()) {
					a_out->charController = cc;
					a_out->ccWorld = cc->GetWorldImpl();
					a_out->ccSystem = *reinterpret_cast<void**>(
						reinterpret_cast<char*>(cc) + 0x20);
				}
			}
			a_out->p3d = a_actor->Get3D();
		}
		__except (EXCEPTION_EXECUTE_HANDLER) {
			a_out->p3d = reinterpret_cast<void*>(-1);
		}
	}

	void LogState(const char* a_tag, std::uint32_t a_seq, const Snapshot& a_s,
	              float a_damage, bool a_sendEvent, bool a_ragdollInstant,
	              const void* a_returnAddr)
	{
		const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleA(nullptr));
		const auto ret = reinterpret_cast<std::uintptr_t>(a_returnAddr);
		REX::INFO("[Dying] {} seq={} form={:08X} base={:08X} race={:08X} raceFlags=0x{:08X} "
		          "dmg={:.2f} send={} ragdollArg={} flags=0x{:08X} life={} sync={} knock={} "
		          "dead={} killQueued={} ragExtra={} niFlags=0x{:08X} "
		          "hp={:.2f} defKill={} defScript={} defTimer={:.2f} "
		          "3D=0x{:X} cc=0x{:X} ccSys=0x{:X} ccWorld=0x{:X} ret=+0x{:X}",
		          a_tag, a_seq, a_s.formID, a_s.baseID, a_s.raceID, a_s.raceFlags,
		          a_damage, a_sendEvent, a_ragdollInstant,
		          a_s.boolFlags, a_s.lifeState, a_s.inSyncAnim, a_s.knockState,
		          a_s.isDead, a_s.killQueued, a_s.hasRagdollExtra, a_s.niFlags,
		          a_s.health, a_s.deferredKill, a_s.scriptDeferredKill, a_s.deferredKillTimer,
		          reinterpret_cast<std::uintptr_t>(a_s.p3d),
		          reinterpret_cast<std::uintptr_t>(a_s.charController),
		          reinterpret_cast<std::uintptr_t>(a_s.ccSystem),
		          reinterpret_cast<std::uintptr_t>(a_s.ccWorld),
		          (ret > base) ? (ret - base) : 0);
	}
#endif

	inline bool IsSpeakingOrSubtitleStuck(RE::Actor* a_actor)
	{
		auto* process = GetProcess(a_actor);
		if (!process) return false;
		auto* hp = process->high;
		if (!hp) return false;
		return hp->voiceState != RE::HighProcessData::VOICE_STATE::kNone ||
		       hp->speakingDeathLine ||
		       !hp->strVoiceSubtitle.empty();
	}

	void CleanDialogueState(RE::Actor* a_actor)
	{
		a_actor->StopCurrentDialogue(true);
		a_actor->EndDialogue();

		auto* mtm = RE::MenuTopicManager::GetSingleton();
		if (mtm) {
			auto speakerRefr = mtm->speaker.get();
			if (speakerRefr && speakerRefr.get() == static_cast<RE::TESObjectREFR*>(a_actor)) {
				mtm->speaker.reset();
				mtm->lastSpeaker.reset();
				mtm->menuOpen = false;
				mtm->leaveMenuOpen = false;
			}
		}

		auto* process = GetProcess(a_actor);
		if (!process) return;
		auto* hp = process->high;
		if (!hp) return;
		hp->voiceState = RE::HighProcessData::VOICE_STATE::kNone;
		hp->speakingDeathLine = false;
		hp->checkDeadTalk = false;
		hp->skipVoiceEndIdleStop = false;
		hp->strVoiceSubtitle = RE::BSFixedStringCS{};
	}

#if DYING_DIAG
	double g_qpcToMs = 0.0;

	inline std::int64_t QpcNow()
	{
		LARGE_INTEGER t;
		QueryPerformanceCounter(&t);
		return t.QuadPart;
	}

	inline double QpcElapsedMs(std::int64_t a_begin, std::int64_t a_end)
	{
		return static_cast<double>(a_end - a_begin) * g_qpcToMs;
	}

	constexpr double kSlowLogThresholdMs = 1.5;
#endif

	void HookedKillImpl(RE::Actor* a_this, RE::Actor* a_attacker, float a_damage,
	                    bool a_sendEvent, bool a_ragdollInstant)
	{
#if DYING_DIAG
		const auto t0 = QpcNow();
		const auto retAddr = _ReturnAddress();
#endif

		const std::uint32_t flagsBefore = a_this ? static_cast<std::uint32_t>(a_this->boolFlags.get()) : 0U;

		const bool inKillMove = a_this->boolFlags.any(RE::Actor::BOOL_FLAGS::kIsInKillMove);
		const bool forceRagdoll = kForceRagdollInstant && !a_ragdollInstant && a_damage == 0.0F && inKillMove;
		if (forceRagdoll) {
			a_ragdollInstant = true;
		}

#if DYING_DIAG
		const auto seq = ++g_seq;
		Snapshot before;
		TakeSnapshot(a_this, &before);
		LogState("KILL-IN ", seq, before, a_damage, a_sendEvent, a_ragdollInstant, retAddr);
#endif

		const bool stuckDialogue = IsSpeakingOrSubtitleStuck(a_this);

		if (stuckDialogue) {
			CleanDialogueState(a_this);
		}
#if DYING_DIAG
		const auto t1 = QpcNow();
#endif

		g_origKillImpl(a_this, a_attacker, a_damage, a_sendEvent, a_ragdollInstant);
#if DYING_DIAG
		const auto t2 = QpcNow();

		Snapshot after;
		TakeSnapshot(a_this, &after);
		LogState("KILL-OUT", seq, after, a_damage, a_sendEvent, a_ragdollInstant, retAddr);
#endif

		const std::uint32_t flagsAfter = a_this ? static_cast<std::uint32_t>(a_this->boolFlags.get()) : 0U;
		const bool wentNoRagdollFallback = (flagsBefore & 0x100) != 0 && (flagsAfter & 0x100) == 0;
		if (wentNoRagdollFallback && a_this->IsDead(false) && (a_this->niFlags.flags & 0x800) == 0) {
			a_this->niFlags.flags |= 0x800;
#if DYING_DIAG
			REX::INFO("[Dying] ragdoll-pending set: form={:08X} life={} cc=0x{:X} ccSys=0x{:X}",
			          after.formID, after.lifeState,
			          reinterpret_cast<std::uintptr_t>(after.charController),
			          reinterpret_cast<std::uintptr_t>(after.ccSystem));
#endif
		}

#if DYING_DIAG
		const auto t3 = t2;

		const double checkMs = QpcElapsedMs(t0, t1);
		const double origMs = QpcElapsedMs(t1, t2);
		const double totalMs = QpcElapsedMs(t0, t3);

		if (stuckDialogue) {
			REX::INFO("[DyingActorStateFix] cleaned stuck dialogue on kill: actor={:08X} "
			          "cleanDialogueMs={:.3f} origKillImplMs={:.3f}",
			          a_this->GetFormID(), checkMs, origMs);
		} else if (totalMs > kSlowLogThresholdMs) {
			REX::INFO("[DyingActorStateFix] slow vanilla kill: actor={:08X} "
			          "origKillImplMs={:.3f} totalMs={:.3f} (no cleanup needed)",
			          a_this->GetFormID(), origMs, totalMs);
		}
#endif
	}

#if DYING_DIAG
	void HookedFixRagdoll(RE::Actor* a_this)
	{
		if (!g_origFixRagdoll.get()) return;

		const bool active = a_this && (a_this->niFlags.flags & 0x800) != 0;
		Snapshot s;
		if (active) {
			TakeSnapshot(a_this, &s);
			LogState("FIX-IN  ", 0, s, 0.0F, true, false, _ReturnAddress());
		}

		g_origFixRagdoll(a_this);

		if (active) {
			Snapshot s2;
			TakeSnapshot(a_this, &s2);
			LogState("FIX-OUT ", 0, s2, 0.0F, true, false, _ReturnAddress());
		}
	}
#endif

	void InstallHook()
	{
		REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE::Actor[0] };
		g_origKillImpl = vtbl.write_vfunc(kKillImplSlot, &HookedKillImpl);
#if DYING_DIAG
		g_origFixRagdoll = vtbl.write_vfunc(kFixRagdollSlot, &HookedFixRagdoll);
		REX::INFO("[DyingActorStateFix] hooks installed: KillImpl=0x{:X} FixRagdoll=0x{:X}",
		          kKillImplSlot, kFixRagdollSlot);
#endif
	}

	constexpr std::uint64_t kProcessMessageSlot = 0x03;
	constexpr std::uint64_t kAdvanceMovieSlot = 0x04;
	constexpr std::uint64_t kGetCanEquipItemSlot = 0x17;
	constexpr std::uint64_t kGetInventoryItemByListIndexSlot = 0x1B;
	constexpr std::uint64_t kToggleItemEquippedSlot = 0x19;

	using ProcessMessage_t = RE::UI_MESSAGE_RESULTS (*)(RE::ContainerMenu*, RE::UIMessage&);
	using AdvanceMovie_t = void (*)(RE::ContainerMenu*, float);
	using GetCanEquipItem_t = bool (*)(RE::ContainerMenu*, std::uint32_t, bool);
	using GetInventoryItemByListIndex_t = const RE::InventoryUserUIInterfaceEntry* (*)(RE::ContainerMenuBase*, bool, std::uint32_t);
	using ToggleItemEquipped_t = void (*)(RE::ContainerMenu*, std::uint32_t, bool);

	ProcessMessage_t g_origProcessMessage;
	AdvanceMovie_t g_origAdvanceMovie;
	GetCanEquipItem_t g_origGetCanEquipItem;
	GetInventoryItemByListIndex_t g_origGetInventoryItemByListIndex;
	ToggleItemEquipped_t g_origToggleItemEquipped;

	std::atomic<bool> g_pendingForceEquip{ false };
	std::atomic<int>  g_forceEquipRetry{ 0 };
	constexpr int     kMaxRetry = 30;
	std::atomic<bool> g_dumpedButtonBar{ false };

	RE::Actor* GetDeadContainerActor(RE::ContainerMenuBase* a_menu)
	{
		auto containerRefr = a_menu->containerRef.get();
		auto* refr = containerRefr.get();
		if (!refr) return nullptr;
		auto* actor = refr->As<RE::Actor>();
		if (!actor || !actor->IsDead(false)) return nullptr;
		return actor;
	}

	bool IsItemArmor(const RE::InventoryUserUIInterfaceEntry& a_entry)
	{
		auto* invIf = RE::BGSInventoryInterface::GetSingleton();
		if (!invIf) return false;
		const auto* invItem = invIf->RequestInventoryItem(a_entry.invHandle.id);
		if (!invItem || !invItem->object) return false;
		return invItem->object->Is(RE::ENUM_FORM_ID::kARMO);
	}

	std::string GetGfxString(const Scaleform::GFx::Value& a_obj, const char* a_field)
	{
		if (!a_obj.HasMember(a_field)) return {};
		Scaleform::GFx::Value val;
		if (!a_obj.GetMember(a_field, &val)) return {};
		if (val.IsString()) return val.GetString();
		return {};
	}

	bool ForceEquipButtonVisible(RE::GameMenuBase* a_menu)
	{
		auto& buttonHintBar = a_menu->buttonHintBar;
		if (!buttonHintBar) return true;
		auto& sourceButtons = buttonHintBar->sourceButtons;
		if (!sourceButtons.IsArray()) return false;

		const auto count = sourceButtons.GetArraySize();
		REX::INFO("[DyingActorStateFix] sourceButtons count={}", count);

		for (std::uint32_t i = 0; i < count; ++i) {
			Scaleform::GFx::Value btn;
			if (!sourceButtons.GetElement(i, &btn)) continue;
			if (!btn.IsObject()) continue;

			auto text = GetGfxString(btn, "ButtonText");
			auto pcKey = GetGfxString(btn, "PCKey");
			Scaleform::GFx::Value visVal;
			bool visible = false;
			if (btn.GetMember("ButtonVisible", &visVal) && visVal.IsBoolean()) {
				visible = visVal.GetBoolean();
			}

			if (!g_dumpedButtonBar.load()) {
				REX::INFO("[DyingActorStateFix] button[{}]: text='{}' pcKey='{}' visible={}",
				          i, text, pcKey, visible);
			}

			bool isEquipButton = (pcKey == "T" || pcKey == "t" ||
			                      text.find("Equip") != std::string::npos ||
			                      text.find("装备") != std::string::npos);

			if (isEquipButton && !visible) {
				btn.SetMember("ButtonVisible", Scaleform::GFx::Value(true));
				REX::INFO("[DyingActorStateFix] forced ButtonVisible=true for '{}' (PCKey={})", text, pcKey);
			}
		}
		g_dumpedButtonBar.store(true);
		return true;
	}

	RE::UI_MESSAGE_RESULTS HookedProcessMessage(RE::ContainerMenu* a_this, RE::UIMessage& a_message)
	{
		const auto result = g_origProcessMessage(a_this, a_message);

		if (*a_message.type != RE::UI_MESSAGE_TYPE::kShow) return result;

		auto* base = static_cast<RE::ContainerMenuBase*>(a_this);
		if (!GetDeadContainerActor(base)) return result;

		auto menuModeRaw = *reinterpret_cast<std::uint32_t*>(
			reinterpret_cast<char*>(a_this) + 0x410);
		REX::INFO("[DyingActorStateFix] dead-actor ContainerMenu kShow: menuMode raw={}", menuModeRaw);

		g_pendingForceEquip.store(true);
		g_forceEquipRetry.store(0);
		g_dumpedButtonBar.store(false);
		return result;
	}

	void HookedAdvanceMovie(RE::ContainerMenu* a_this, float a_interval)
	{
		g_origAdvanceMovie(a_this, a_interval);

		if (!g_pendingForceEquip.load()) return;
		if (g_forceEquipRetry.fetch_add(1) >= kMaxRetry) {
			g_pendingForceEquip.store(false);
			REX::WARN("[DyingActorStateFix] ForceEquipButton retry exhausted after {} frames", kMaxRetry);
			return;
		}
		if (ForceEquipButtonVisible(static_cast<RE::GameMenuBase*>(a_this))) {
			g_pendingForceEquip.store(false);
		}
	}

	bool HookedGetCanEquipItem(RE::ContainerMenu* a_this, std::uint32_t a_itemIndex, bool a_inContainer)
	{
		const bool origResult = g_origGetCanEquipItem(a_this, a_itemIndex, a_inContainer);
		if (origResult) return true;

		auto* base = static_cast<RE::ContainerMenuBase*>(a_this);
		if (!GetDeadContainerActor(base)) return false;

		if (!g_origGetInventoryItemByListIndex) return false;
		const auto* entry = g_origGetInventoryItemByListIndex(base, a_inContainer, a_itemIndex);
		if (!entry) return false;
		return IsItemArmor(*entry);
	}

	void HookedToggleItemEquipped(RE::ContainerMenu* a_this, std::uint32_t a_itemIndex, bool a_inContainer)
	{
		auto* base = static_cast<RE::ContainerMenuBase*>(a_this);
		auto* deadActor = GetDeadContainerActor(base);
		REX::INFO("[DyingActorStateFix] ToggleItemEquipped: idx={} inContainer={} deadActor={}",
		          a_itemIndex, a_inContainer, deadActor != nullptr);
		g_origToggleItemEquipped(a_this, a_itemIndex, a_inContainer);
	}

	void InstallContainerMenuHook()
	{
		REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE::ContainerMenu[0] };
		const auto* vtblPtr = reinterpret_cast<const std::uintptr_t*>(vtbl.address());

		g_origProcessMessage = reinterpret_cast<ProcessMessage_t>(
			vtbl.write_vfunc(kProcessMessageSlot, &HookedProcessMessage));

		g_origAdvanceMovie = reinterpret_cast<AdvanceMovie_t>(
			vtbl.write_vfunc(kAdvanceMovieSlot, &HookedAdvanceMovie));

		g_origGetCanEquipItem = reinterpret_cast<GetCanEquipItem_t>(
			vtbl.write_vfunc(kGetCanEquipItemSlot, &HookedGetCanEquipItem));

		g_origGetInventoryItemByListIndex =
			reinterpret_cast<GetInventoryItemByListIndex_t>(vtblPtr[kGetInventoryItemByListIndexSlot]);

		g_origToggleItemEquipped = reinterpret_cast<ToggleItemEquipped_t>(
			vtbl.write_vfunc(kToggleItemEquippedSlot, &HookedToggleItemEquipped));

		REX::INFO("[DyingActorStateFix] ContainerMenu hooks installed: "
		          "ProcessMessage(0x{:X}) AdvanceMovie(0x{:X}) GetCanEquipItem(0x{:X}) ToggleItemEquipped(0x{:X})",
		          kProcessMessageSlot, kAdvanceMovieSlot, kGetCanEquipItemSlot, kToggleItemEquippedSlot);
	}
}

F4SE_PLUGIN_QUERY(const F4SE::QueryInterface* a_f4se, F4SE::PluginInfo* a_info)
{
	if (const auto data = F4SE::PluginVersionData::GetSingleton()) {
		a_info->infoVersion = F4SE::PluginInfo::kVersion;
		a_info->name = data->GetPluginName().data();
		a_info->version = data->GetPluginVersion().pack();
	}

	const auto ver = a_f4se->RuntimeVersion();
	if (ver < REL::Version(F4SE::RUNTIME_1_10_163)) {
		REX::ERROR("[DyingActorStateFix] unsupported runtime version {}", ver);
		return false;
	}

	return true;
}

F4SE_PLUGIN_LOAD(const F4SE::LoadInterface* a_f4se)
{
	F4SE::Init(a_f4se);

#if DYING_DIAG
	{
		LARGE_INTEGER freq;
		QueryPerformanceFrequency(&freq);
		g_qpcToMs = 1000.0 / static_cast<double>(freq.QuadPart);
	}
#endif

	REX::INFO("[DyingActorStateFix] loaded");

	InstallHook();

	InstallContainerMenuHook();
	return true;
}
