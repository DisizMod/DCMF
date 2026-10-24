#pragma once

#include "BaseFunctions.h"

namespace Functions
{
	void RegisterFunctions();

	[[nodiscard]] std::unique_ptr<IFunction> CreateFunction(std::string_view a_functionName);

	// Used by the copied BaseFunctions.cpp when it deserializes a nested set.
	[[nodiscard]] std::unique_ptr<IFunction> CreateFunctionFromJson(rapidjson::Value& a_value, FunctionSet* a_parentFunctionSet = nullptr);
	[[nodiscard]] std::unique_ptr<IFunction> DuplicateFunction(const std::unique_ptr<IFunction>& a_function);
	[[nodiscard]] std::unique_ptr<FunctionSet> DuplicateFunctionSet(FunctionSet* a_functionSetToDuplicate);

	// ---- structure -------------------------------------------------------

	class CONDITIONFunction : public FunctionBase
	{
	public:
		CONDITIONFunction()
		{
			conditionComponent = AddComponent<ConditionFunctionComponent>("Conditions");
		}

		[[nodiscard]] RE::BSString GetArgument() const override { return conditionComponent->GetArgument(); }
		[[nodiscard]] RE::BSString GetName() const override { return "CONDITION"sv.data(); }
		[[nodiscard]] RE::BSString GetDescription() const override { return "Run a set of functions only if the specified conditions evaluate to true."sv.data(); }
		[[nodiscard]] constexpr REL::Version GetRequiredVersion() const override { return { 3, 0, 0 }; }

		ConditionFunctionComponent* conditionComponent;

	protected:
		bool RunImpl(RE::TESObjectREFR* a_refr, void* a_parentSubMod) const override;
	};

	class RANDOMFunctionComponent : public MultiFunctionComponent
	{
	public:
		RANDOMFunctionComponent(const IFunction* a_parentFunction, const char* a_name, const char* a_description = "") :
			MultiFunctionComponent(a_parentFunction, a_name, a_description)
		{
			std::function<void()> fun = std::bind(&RANDOMFunctionComponent::UpdateWeightCache, this);
			functionSet->AddOnDirtyCallback(fun);
		}

		void InitializeComponent(void* a_value) override;
		void SerializeComponent(void* a_value, void* a_allocator) override;

		bool DisplayInUI(bool a_bEditable, float a_firstColumnWidthPercent) override;

		bool Run(RE::TESObjectREFR* a_refr, void* a_parentSubMod) const override;

		void UpdateWeightCache();

		std::vector<float> weights;

	protected:
		void UpdateWeightCacheImpl();

		mutable SharedLock _lock;
		std::vector<IFunction*> _functions;
		std::vector<float> _cumulativeWeights;
	};

	class RANDOMFunction : public FunctionBase
	{
	public:
		RANDOMFunction()
		{
			functionsComponent = AddComponent<RANDOMFunctionComponent>("Functions");
		}

		[[nodiscard]] RE::BSString GetArgument() const override { return functionsComponent->GetArgument(); }
		[[nodiscard]] RE::BSString GetName() const override { return "RANDOM"sv.data(); }
		[[nodiscard]] RE::BSString GetDescription() const override { return "Runs one of the child functions, picked at random by weight."sv.data(); }
		[[nodiscard]] constexpr REL::Version GetRequiredVersion() const override { return { 3, 0, 0 }; }

		RANDOMFunctionComponent* functionsComponent;

	protected:
		bool RunImpl(RE::TESObjectREFR* a_refr, void* a_parentSubMod) const override;
	};

	class ONEFunction : public FunctionBase
	{
	public:
		ONEFunction()
		{
			functionsComponent = AddComponent<MultiFunctionComponent>("Functions");
		}

		[[nodiscard]] RE::BSString GetArgument() const override { return functionsComponent->GetArgument(); }
		[[nodiscard]] RE::BSString GetName() const override { return "ONE"sv.data(); }
		[[nodiscard]] RE::BSString GetDescription() const override { return "Runs the first child function that succeeds."sv.data(); }
		[[nodiscard]] constexpr REL::Version GetRequiredVersion() const override { return { 3, 0, 0 }; }

		MultiFunctionComponent* functionsComponent;

	protected:
		bool RunImpl(RE::TESObjectREFR* a_refr, void* a_parentSubMod) const override;
	};

	// ---- leaves ----------------------------------------------------------

	// Looping sounds PlaySound started, stopped as their clip or modifier ends or their time is up
	void StopSounds(RE::TESObjectREFR* a_refr, const SubMod* a_subMod);
	void UpdateSounds(float a_now);

	// When a looping sound stops; shown only for one
	class SoundStopFunctionComponent : public ICustomFunctionComponent
	{
	public:
		enum class Stop : std::uint8_t
		{
			kDeactivate,
			kTime
		};

		SoundStopFunctionComponent(const IFunction* a_parentFunction, const char* a_name, const char* a_description = "") :
			ICustomFunctionComponent(a_parentFunction, a_name, a_description) {}

		void InitializeComponent(void* a_value) override;
		void SerializeComponent(void* a_value, void* a_allocator) override;

		bool DisplayInUI(bool a_bEditable, float a_firstColumnWidthPercent) override;

		[[nodiscard]] RE::BSString GetArgument() const override;
		[[nodiscard]] RE::BSString GetDefaultDescription() const override { return "When the looping sound stops."sv.data(); }
		[[nodiscard]] bool IsValid() const override { return true; }
		[[nodiscard]] bool IsShown() const override;

		// In an On Deactivate set nothing is left to end it, so only a time
		[[nodiscard]] Stop GetStop() const;

		Stop stop = Stop::kDeactivate;
	};

	// The looping sound's time, shown only when it stops after one
	class SoundDurationFunctionComponent : public NumericFunctionComponent
	{
	public:
		using NumericFunctionComponent::NumericFunctionComponent;

		[[nodiscard]] bool IsShown() const override;
	};

	// A component shown only while the rest of its function asks for it
	template <class Base>
	class ShownWhenFunctionComponent : public Base
	{
	public:
		using Base::Base;

		[[nodiscard]] bool IsShown() const override { return !shownWhen || shownWhen(); }

		std::function<bool()> shownWhen;
	};

	// One of a few named choices as a text slider, saved by its key
	class ChoiceFunctionComponent : public ICustomFunctionComponent
	{
	public:
		struct Choice
		{
			std::string_view key;
			std::string_view label;
		};

		ChoiceFunctionComponent(const IFunction* a_parentFunction, const char* a_name, const char* a_description, std::vector<Choice> a_choices) :
			ICustomFunctionComponent(a_parentFunction, a_name, a_description), choices(std::move(a_choices)) {}

		void InitializeComponent(void* a_value) override;
		void SerializeComponent(void* a_value, void* a_allocator) override;

		bool DisplayInUI(bool a_bEditable, float a_firstColumnWidthPercent) override;

		[[nodiscard]] RE::BSString GetArgument() const override { return choices[Get()].label.data(); }
		[[nodiscard]] RE::BSString GetDefaultDescription() const override { return ""sv.data(); }
		[[nodiscard]] bool IsValid() const override { return true; }
		[[nodiscard]] bool IsShown() const override { return !shownWhen || shownWhen(); }

		// The choice in effect: one before the first allowed counts as the first allowed, one past the last as the last
		[[nodiscard]] std::size_t Get() const;

		std::vector<Choice> choices;
		std::size_t index = 0;
		std::function<std::size_t()> firstAllowed;
		std::function<std::size_t()> lastAllowed;
		std::function<bool()> shownWhen;
	};

	// Items EquipItem put on, taken off as their clip or modifier ends or their time is up
	void StopEquips(RE::TESObjectREFR* a_refr, const SubMod* a_subMod);
	void UpdateEquips(float a_now);

	class EquipItemFunction : public FunctionBase
	{
	public:
		enum Unequip : std::size_t
		{
			kUntilDeactivate,
			kAfterTime,
			kUntilUnequipped
		};

		EquipItemFunction();

		[[nodiscard]] RE::BSString GetArgument() const override { return itemComponent->GetArgument(); }
		[[nodiscard]] RE::BSString GetName() const override { return "EquipItem"sv.data(); }
		[[nodiscard]] RE::BSString GetDescription() const override { return "Equips an item on the ref, and takes it off again as chosen."sv.data(); }
		[[nodiscard]] constexpr REL::Version GetRequiredVersion() const override { return { 1, 4, 0 }; }

		FormFunctionComponent* itemComponent;
		ChoiceFunctionComponent* handComponent;
		BoolFunctionComponent* addComponent;
		ChoiceFunctionComponent* unequipComponent;
		ShownWhenFunctionComponent<NumericFunctionComponent>* durationComponent;
		ShownWhenFunctionComponent<BoolFunctionComponent>* removeAddedComponent;
		ShownWhenFunctionComponent<BoolFunctionComponent>* lockedComponent;
		ShownWhenFunctionComponent<BoolFunctionComponent>* skipLockedComponent;

	protected:
		bool RunImpl(RE::TESObjectREFR* a_refr, void* a_parentSubMod) const override;
	};

	class UnequipSlotFunction : public FunctionBase
	{
	public:
		UnequipSlotFunction();

		[[nodiscard]] RE::BSString GetArgument() const override;
		[[nodiscard]] RE::BSString GetName() const override { return "UnequipSlot"sv.data(); }
		[[nodiscard]] RE::BSString GetDescription() const override { return "Unequips the item worn in the slot."sv.data(); }
		[[nodiscard]] constexpr REL::Version GetRequiredVersion() const override { return { 1, 4, 0 }; }

		NumericFunctionComponent* slotComponent;
		BoolFunctionComponent* skipLockedComponent;

	protected:
		bool RunImpl(RE::TESObjectREFR* a_refr, void* a_parentSubMod) const override;
	};

	class PlaySoundFunction : public FunctionBase
	{
	public:
		PlaySoundFunction()
		{
			formComponent = AddComponent<FormFunctionComponent>("Sound FormID", ""sv, RE::FormType::SoundRecord);
			stopComponent = AddComponent<SoundStopFunctionComponent>("Stop", "When the looping sound stops: as this clip or modifier ends, or after a time. In On Deactivate only after a time.");
			durationComponent = AddComponent<SoundDurationFunctionComponent>("Duration", "Seconds the looping sound plays. Right click to type a longer time.");
			durationComponent->SetForcedType(Components::NumericValue::Type::kStaticValue);
			durationComponent->SetStaticRange(0.f, 10.f);
			durationComponent->SetStaticValue(1.f);
		}

		// Its descriptor loops
		[[nodiscard]] bool IsLooping() const;

		[[nodiscard]] RE::BSString GetArgument() const override { return formComponent->GetArgument(); }
		[[nodiscard]] RE::BSString GetName() const override { return "PlaySound"sv.data(); }
		[[nodiscard]] RE::BSString GetDescription() const override { return "Plays a sound at the ref's location."sv.data(); }
		[[nodiscard]] constexpr REL::Version GetRequiredVersion() const override { return { 3, 0, 0 }; }

		FormFunctionComponent* formComponent;
		SoundStopFunctionComponent* stopComponent;
		SoundDurationFunctionComponent* durationComponent;

	protected:
		bool RunImpl(RE::TESObjectREFR* a_refr, void* a_parentSubMod) const override;
	};

	class SendAnimEventFunction : public FunctionBase
	{
	public:
		SendAnimEventFunction();

		[[nodiscard]] RE::BSString GetArgument() const override { return eventNameComponent->GetTextValue(); }
		[[nodiscard]] RE::BSString GetName() const override { return "SendAnimEvent"sv.data(); }
		[[nodiscard]] RE::BSString GetDescription() const override { return "Sends a behavior graph event."sv.data(); }
		[[nodiscard]] constexpr REL::Version GetRequiredVersion() const override { return { 1, 0, 0 }; }

		TextFunctionComponent* eventNameComponent;

	protected:
		bool RunImpl(RE::TESObjectREFR* a_refr, void* a_parentSubMod) const override;
	};

	// A form that may be left empty, for an option that does nothing then
	class OptionalFormFunctionComponent : public FormFunctionComponent
	{
	public:
		using FormFunctionComponent::FormFunctionComponent;

		[[nodiscard]] bool IsValid() const override { return true; }
	};

	class PlayDialogueFunction : public FunctionBase
	{
	public:
		PlayDialogueFunction();

		[[nodiscard]] RE::BSString GetArgument() const override { return topicComponent->GetArgument(); }
		[[nodiscard]] RE::BSString GetName() const override { return "PlayDialogue"sv.data(); }
		[[nodiscard]] RE::BSString GetDescription() const override { return "Has the ref say a dialogue topic, as Papyrus's Say does: the first of its lines whose conditions hold for the ref, voiced, lip synced and subtitled. Nothing while the ref is already talking."sv.data(); }
		[[nodiscard]] constexpr REL::Version GetRequiredVersion() const override { return { 3, 0, 0 }; }

		FormFunctionComponent* topicComponent;
		BoolFunctionComponent* inHeadComponent;
		ChoiceFunctionComponent* ifTalkingComponent;

	protected:
		bool RunImpl(RE::TESObjectREFR* a_refr, void* a_parentSubMod) const override;
	};

	class PlayVoiceLineFunction : public FunctionBase
	{
	public:
		enum Source : std::size_t
		{
			kVanilla,
			kDbvo,
			kDbrev
		};

		PlayVoiceLineFunction();

		[[nodiscard]] RE::BSString GetArgument() const override;
		[[nodiscard]] RE::BSString GetName() const override { return "PlayVoiceLine"sv.data(); }
		[[nodiscard]] RE::BSString GetDescription() const override { return "Has the ref say a recorded line: a dialogue line in a voice type of choice, or a player line of the DBVO or DBReV voice pack."sv.data(); }
		[[nodiscard]] constexpr REL::Version GetRequiredVersion() const override { return { 1, 4, 0 }; }

		ChoiceFunctionComponent* sourceComponent;
		ShownWhenFunctionComponent<OptionalFormFunctionComponent>* lineComponent;
		ShownWhenFunctionComponent<OptionalFormFunctionComponent>* voiceComponent;
		ShownWhenFunctionComponent<BoolFunctionComponent>* inHeadComponent;
		ShownWhenFunctionComponent<TextFunctionComponent>* textComponent;
		ShownWhenFunctionComponent<OptionalFormFunctionComponent>* dbrevLineComponent;
		ChoiceFunctionComponent* ifTalkingComponent;

	protected:
		bool RunImpl(RE::TESObjectREFR* a_refr, void* a_parentSubMod) const override;
	};
}
