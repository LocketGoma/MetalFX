#include "MetalFX.h"
#include "MetalFXHelper.h"
#include "MetalFXSpatialUpscalerCore.h"
#include "MetalFXSettings.h"
#include "MetalFXTemporalUpscalerCore.h"
#include "MetalFXUpscalerCore.h"
#include "MetalFXViewExtension.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "HAL/IConsoleManager.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/CommandLine.h"
#include "Misc/OutputDevice.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "RenderingThread.h"
#include "ShaderCore.h"

#if PLATFORM_MAC && !UE_BUILD_SHIPPING
#include "Containers/Ticker.h"
#include "HAL/PlatformTime.h"
#include "SceneUtils.h"
#endif

DEFINE_LOG_CATEGORY(LogMetalFX);

#if METALFX_PLUGIN_ENABLED
static TAutoConsoleVariable<bool> CVarMetalFXInitializeOnStartup(
	TEXT("r.MetalFX.InitializeOnStartup"),
	false,
	TEXT("Initialize MetalFX after the RHI is ready. Configure in MetalFX project settings or Engine.ini, or pass -MetalFXInitializeOnStartup."),
	ECVF_ReadOnly);
#endif

static void SetBoolCVarWithCurrentPriorityIfChanged(IConsoleVariable* CVar, bool Value)
{
	if (CVar && CVar->GetBool() != Value)
	{
		CVar->SetWithCurrentPriority(Value);
	}
}

static void SetIntCVarWithCurrentPriorityIfChanged(IConsoleVariable* CVar, int32 Value)
{
	if (CVar && CVar->GetInt() != Value)
	{
		CVar->SetWithCurrentPriority(Value);
	}
}

static void SetFloatCVarWithCurrentPriorityIfChanged(IConsoleVariable* CVar, float Value)
{
	if (CVar && !FMath::IsNearlyEqual(CVar->GetFloat(), Value))
	{
		CVar->SetWithCurrentPriority(Value);
	}
}

#if PLATFORM_MAC && !UE_BUILD_SHIPPING
static constexpr TCHAR MetalFXToggleTestHelp[] =
	TEXT("<Mode> <IntervalSeconds> <RepeatCount>  (모드 / 반복 시간(초) / 반복 횟수)\n")
	TEXT("Mode is a MetalFX QualityMode (0-5). Off uses the preset percentage directly. On enables MetalFX from a 100% base.\n")
	TEXT("IntervalSeconds is the time per phase. RepeatCount counts Off/On pairs.\n")
	TEXT("Off uses TAA at the input resolution, with nearest filtering for display. TSR, TAA upsampling and sharpening are disabled.\n")
	TEXT("Example: MetalFX.ToggleTest 3 5 4 alternates Off and MetalFX On at 50%.\n")
	TEXT("MetalFX.ToggleTest Stop restores the settings from before the test.");

class FMetalFXToggleTest
{
public:
	FMetalFXToggleTest()
		: Command(TEXT("MetalFX.ToggleTest"), MetalFXToggleTestHelp,
			FConsoleCommandWithArgsAndOutputDeviceDelegate::CreateRaw(this, &FMetalFXToggleTest::Execute))
	{
	}

	~FMetalFXToggleTest()
	{
		Stop();
	}

private:
	struct FConsoleOverride
	{
		void Capture(const TCHAR* Name)
		{
			Variable = IConsoleManager::Get().FindConsoleVariable(Name);
			OriginalValue = Variable ? Variable->GetFloat() : 0.0f;
		}

		void Apply(float Value) const
		{
			SetFloatCVarWithCurrentPriorityIfChanged(Variable, Value);
		}

		void Restore() const
		{
			Apply(OriginalValue);
		}

		IConsoleVariable* Variable = nullptr;
		float OriginalValue = 0.0f;
	};

	void Execute(const TArray<FString>& Args, FOutputDevice& Output)
	{
		check(IsInGameThread());
		if (Args.Num() == 1 && Args[0].Equals(TEXT("Stop"), ESearchCase::IgnoreCase))
		{
			Stop();
			Output.Log(TEXT("MetalFX.ToggleTest stopped."));
			return;
		}
		if (Args.Num() != 3)
		{
			Output.Log(MetalFXToggleTestHelp);
			return;
		}

		TCHAR* ModeEnd = nullptr;
		const int64 Mode = FCString::Strtoi64(*Args[0], &ModeEnd, 10);
		const double Interval = FCString::Atod(*Args[1]);
		TCHAR* CountEnd = nullptr;
		const int64 RepeatCount = FCString::Strtoi64(*Args[2], &CountEnd, 10);
		if (Args[0].IsEmpty() || *ModeEnd != 0 || Mode < 0 || Mode >= static_cast<int64>(EMetalFXQualityMode::Min) ||
			!Args[1].IsNumeric() || !FMath::IsFinite(Interval) || Interval <= 0 ||
			Args[2].IsEmpty() || *CountEnd != 0 || RepeatCount < 1 || RepeatCount > MAX_int32)
		{
			Output.Log(MetalFXToggleTestHelp);
			return;
		}

		const auto UpscalerType = static_cast<EMetalFXUpscalerType>(CVarMetalFXUpscalerMode.GetValueOnGameThread());
		if (UpscalerType != EMetalFXUpscalerType::Temporal && UpscalerType != EMetalFXUpscalerType::Spatial)
		{
			Output.Log(TEXT("MetalFX.ToggleTest requires the Temporal or Spatial MetalFX upscaler mode."));
			return;
		}

		Stop();
		bUseTemporalUpscaler = UpscalerType == EMetalFXUpscalerType::Temporal;
		bPreviousEnabled = CVarEnableMetalFX.GetValueOnGameThread();
		PreviousQualityMode = CVarMetalFXQualityMode.GetValueOnGameThread();
		bPreviousAutoScaling = CVarMetalFXAutoScalingFromEngine.GetValueOnGameThread();

		// Disabling MetalFX releases its Screen Percentage override before we capture the baseline.
		SetBoolCVarWithCurrentPriorityIfChanged(CVarEnableMetalFX.AsVariable(), false);
		AntiAliasing.Capture(TEXT("r.AntiAliasingMethod"));
		TemporalUpsampling.Capture(TEXT("r.TemporalAA.Upsampling"));
		PrimaryScreenPercentage.Capture(TEXT("r.ScreenPercentage"));
		SecondaryScreenPercentage.Capture(TEXT("r.SecondaryScreenPercentage.GameViewport"));
		DynamicResolution.Capture(TEXT("r.DynamicRes.OperationMode"));
		TonemapperSharpen.Capture(TEXT("r.Tonemapper.Sharpen"));
		SpatialUpscaleQuality.Capture(TEXT("r.Upscale.Quality"));
		if (GIsEditor)
		{
			bPreviousEnableInEditor = CVarEnableMetalFXInEditor.GetValueOnGameThread();
			SetBoolCVarWithCurrentPriorityIfChanged(CVarEnableMetalFXInEditor.AsVariable(), true);
		}

		TestScreenPercentage = ConvertMetalFXQualityModeToScreenPercentage(static_cast<int32>(Mode));
		DynamicResolution.Apply(0.0f);
		SecondaryScreenPercentage.Apply(100.0f);
		SetBoolCVarWithCurrentPriorityIfChanged(CVarMetalFXAutoScalingFromEngine.AsVariable(), false);
		SetIntCVarWithCurrentPriorityIfChanged(CVarMetalFXQualityMode.AsVariable(), static_cast<int32>(Mode));
		ApplyPhase(false);

		RemainingPhases = RepeatCount * 2;
		NextSwitchTime = FPlatformTime::Seconds() + Interval;
		Ticker = FTSTicker::GetCoreTicker().AddTicker(TEXT("MetalFX.ToggleTest"), 0, [this, Interval](float)
		{
			if (FPlatformTime::Seconds() < NextSwitchTime)
			{
				return true;
			}
			if (--RemainingPhases == 0)
			{
				Ticker.Reset();
				RestoreSettings();
				UE_LOG(LogMetalFX, Display, TEXT("MetalFX.ToggleTest complete. Restored previous settings."));
				return false;
			}

			const bool bEnabled = RemainingPhases % 2 != 0;
			ApplyPhase(bEnabled);
			NextSwitchTime = FPlatformTime::Seconds() + Interval;
			UE_LOG(LogMetalFX, Display, TEXT("MetalFX.ToggleTest %s."), bEnabled ? TEXT("On") : TEXT("Off"));
			return true;
		});
		Output.Logf(TEXT("MetalFX.ToggleTest Off. Mode %d, %.1f%% screen percentage, %.3g seconds per phase, %d pairs."),
			static_cast<int32>(Mode), TestScreenPercentage, Interval, static_cast<int32>(RepeatCount));
	}

	void ApplyPhase(bool bEnableMetalFX)
	{
		if (bEnableMetalFX)
		{
			TonemapperSharpen.Restore();
			SpatialUpscaleQuality.Restore();
			AntiAliasing.Apply(bUseTemporalUpscaler ? AAM_TemporalAA : AAM_None);
			TemporalUpsampling.Apply(bUseTemporalUpscaler ? 1.0f : 0.0f);
			// Let MetalFX apply the preset from a full base instead of inheriting the Off percentage.
			PrimaryScreenPercentage.Apply(100.0f);
			SetBoolCVarWithCurrentPriorityIfChanged(CVarEnableMetalFX.AsVariable(), true);
		}
		else
		{
			SetBoolCVarWithCurrentPriorityIfChanged(CVarEnableMetalFX.AsVariable(), false);
			PrimaryScreenPercentage.Apply(TestScreenPercentage);
			AntiAliasing.Apply(AAM_TemporalAA);
			TemporalUpsampling.Apply(0.0f);
			TonemapperSharpen.Apply(0.0f);
			SpatialUpscaleQuality.Apply(0.0f);
		}
	}

	void Stop()
	{
		if (Ticker.IsValid())
		{
			FTSTicker::RemoveTicker(Ticker);
			Ticker.Reset();
			RestoreSettings();
		}
	}

	void RestoreSettings()
	{
		SetBoolCVarWithCurrentPriorityIfChanged(CVarEnableMetalFX.AsVariable(), false);
		AntiAliasing.Restore();
		TemporalUpsampling.Restore();
		PrimaryScreenPercentage.Restore();
		SecondaryScreenPercentage.Restore();
		DynamicResolution.Restore();
		TonemapperSharpen.Restore();
		SpatialUpscaleQuality.Restore();
		SetBoolCVarWithCurrentPriorityIfChanged(CVarMetalFXAutoScalingFromEngine.AsVariable(), bPreviousAutoScaling);
		SetIntCVarWithCurrentPriorityIfChanged(CVarMetalFXQualityMode.AsVariable(), PreviousQualityMode);
		if (GIsEditor)
		{
			SetBoolCVarWithCurrentPriorityIfChanged(CVarEnableMetalFXInEditor.AsVariable(), bPreviousEnableInEditor);
		}
		SetBoolCVarWithCurrentPriorityIfChanged(CVarEnableMetalFX.AsVariable(), bPreviousEnabled);
	}

	FAutoConsoleCommandWithArgsAndOutputDevice Command;
	FTSTicker::FDelegateHandle Ticker;
	FConsoleOverride AntiAliasing;
	FConsoleOverride TemporalUpsampling;
	FConsoleOverride PrimaryScreenPercentage;
	FConsoleOverride SecondaryScreenPercentage;
	FConsoleOverride DynamicResolution;
	FConsoleOverride TonemapperSharpen;
	FConsoleOverride SpatialUpscaleQuality;
	bool bUseTemporalUpscaler = false;
	bool bPreviousEnabled = false;
	bool bPreviousEnableInEditor = false;
	bool bPreviousAutoScaling = false;
	int32 PreviousQualityMode = 0;
	float TestScreenPercentage = 100.0f;
	int64 RemainingPhases = 0;
	double NextSwitchTime = 0;
};
#endif

IMPLEMENT_MODULE(FMetalFXModule, MetalFX)

FMetalFXModule::~FMetalFXModule() = default;

static void ApplyMetalFXSettingsToCVars(const UMetalFXSettings& Settings)
{
	// CVar 세팅
	// Use the registered CVar objects directly. Repeating case-sensitive string
	// lookups here made settings import vulnerable to spelling drift.
	SetBoolCVarWithCurrentPriorityIfChanged(CVarEnableMetalFXInEditor.AsVariable(), Settings.bEnableInEditor);
	SetBoolCVarWithCurrentPriorityIfChanged(CVarMetalFXDebugDisplay.AsVariable(), Settings.bDebugDisplay);
	SetIntCVarWithCurrentPriorityIfChanged(CVarMetalFXUpscalerMode.AsVariable(), static_cast<int32>(Settings.UpscalerMode));
	SetFloatCVarWithCurrentPriorityIfChanged(CVarMetalFXSharpness.AsVariable(), Settings.Sharpness);
	SetIntCVarWithCurrentPriorityIfChanged(CVarMetalFXQualityMode.AsVariable(), static_cast<int32>(Settings.QualityMode));
	SetBoolCVarWithCurrentPriorityIfChanged(CVarMetalFXAutoScalingFromEngine.AsVariable(), Settings.bAutoScalingFromEngine);
	SetIntCVarWithCurrentPriorityIfChanged(CVarMetalFXJitterMode.AsVariable(), Settings.JitterMode);
	SetFloatCVarWithCurrentPriorityIfChanged(CVarMetalFXMotionVectorScaleX.AsVariable(), Settings.MotionVectorScaleX);
	SetFloatCVarWithCurrentPriorityIfChanged(CVarMetalFXMotionVectorScaleY.AsVariable(), Settings.MotionVectorScaleY);

	// Refresh the controller only after both quality inputs are finalized.
	ApplyMetalFXQualityModeToScreenPercentage(Settings.QualityMode);

	// Apply project defaults while honoring higher-priority console variable settings.
	const auto ApplyProjectBoolDefault = [](IConsoleVariable* CVar, bool Value)
	{
		if ((CVar->GetFlags() & ECVF_SetByMask) <= ECVF_SetByProjectSetting && CVar->GetBool() != Value)
		{
			CVar->Set(Value ? 1 : 0, ECVF_SetByProjectSetting);
		}
	};
#if METALFX_PLUGIN_ENABLED
	ApplyProjectBoolDefault(CVarMetalFXInitializeOnStartup.AsVariable(), Settings.bInitializeOnStartup);
#endif
	ApplyProjectBoolDefault(CVarEnableMetalFX.AsVariable(), Settings.bEnabled);
}

template <typename TCore>
static TCore* GetTypedMetalFXCore(FMetalFXUpscalerCore* Core, EMetalFXUpscalerType ExpectedType, const TCHAR* CoreName)
{
	if (!Core)
	{
		UE_LOG(LogMetalFX, Error, TEXT("MetalFX %s Core request failed because the Core has not been created."), CoreName);
		return nullptr;
	}

	if (!Core->IsInitialized())
	{
		UE_LOG(LogMetalFX, Error, TEXT("MetalFX %s Core request failed because the Core is not initialized."), CoreName);
		return nullptr;
	}

	if (Core->GetUpscalerType() != ExpectedType)
	{
		UE_LOG(LogMetalFX, Error, TEXT("MetalFX %s Core request failed because the selected Core mode is %d."), CoreName, static_cast<int32>(Core->GetUpscalerType()));
		return nullptr;
	}

	return static_cast<TCore*>(Core);
}

//----------------------Macro Checker--------------------
#if METALFX_PLUGIN_ENABLED
//Valid Mac Environment Check
#if (WITH_METALFX_TARGET_MAC && !PLATFORM_MAC) || (!WITH_METALFX_TARGET_MAC && PLATFORM_MAC)
#error "MetalFX Mac target definitions do not match PLATFORM_MAC."
#endif

//Valid iOS Environment Check
#if (WITH_METALFX_TARGET_IOS && !PLATFORM_IOS) || (!WITH_METALFX_TARGET_IOS && PLATFORM_IOS)
#error "MetalFX iOS target definitions do not match PLATFORM_IOS."
#endif

//Type Duplicated Check
#if METALFX_NATIVE && METALFX_METALCPP
#error "MetalFX must select exactly one Metal API binding."
#endif

//Type Not Selected Check
#if !(METALFX_NATIVE || METALFX_METALCPP)
#error "MetalFX must select a Metal API binding when the plugin is enabled."
#endif
#endif
//----------------------Macro Checker--------------------(End)

void FMetalFXModule::StartupModule()
{
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("MetalFX"));
	if (Plugin)
	{
		const FString ShaderDirectory = FPaths::Combine(Plugin->GetBaseDir(), TEXT("Shaders"));
		AddShaderSourceDirectoryMapping(TEXT("/Plugin/MetalFX"), ShaderDirectory);
	}

	if (IsRunningCommandlet())
	{
		return;
	}

	if (FApp::IsGame() || GIsEditor)
	{
		//콘솔 설정 추가
		// Apply startup settings after the RHI is ready so MetalFX can initialize on demand.
		OnPostRHIInitialized = FCoreDelegates::OnPostEngineInit.AddRaw(this, &FMetalFXModule::HandlePostRHIInitialized);
		UE_LOG(LogMetalFX, Log, TEXT("MetalFX Upscaling Module Start"));
	}
}

void FMetalFXModule::ShutdownModule()
{
#if PLATFORM_MAC && !UE_BUILD_SHIPPING
	ToggleTest.Reset();
#endif
	// Finalize Screen Percentage ownership. Production restores the activation
	// snapshot, while METALFX_DEBUG preserves the current test value.
	RestoreMetalFXScreenPercentage();

	FCoreDelegates::OnPostEngineInit.Remove(OnPostRHIInitialized);
	for (IConsoleCommand*& Command : InitializeConsoleCommands)
	{
		if (Command)
		{
			IConsoleManager::Get().UnregisterConsoleObject(Command, false);
			Command = nullptr;
		}
	}
	if (OnMetalFXEnabledChanged.IsValid())
	{
		CVarEnableMetalFX.AsVariable()->OnChangedDelegate().Remove(OnMetalFXEnabledChanged);
		CVarMetalFXUpscalerMode.AsVariable()->OnChangedDelegate().Remove(OnMetalFXUpscalerModeChanged);
		CVarEnableMetalFXInEditor.AsVariable()->OnChangedDelegate().Remove(OnMetalFXEnableInEditorChanged);
	}

	// Stop new ViewExtension activation before destroying the module-owned Core.
	EligibleUpscalerType = EMetalFXUpscalerType::None;
	bRuntimeInitializationAttempted = false;
	MetalSupport = EMetalSupportDevice::NotSupported;
	MetalFXSupport = EMetalFXSupportReason::NotSupported;
	SupportedUpscalerType = EMetalFXUpscalerType::None;
	MetalFXViewExtension = nullptr;

	// Existing ViewFamily upscaler adapters and queued RDG/RHI lambdas only keep
	// non-owning Core pointers, so finish render work before releasing the Core.
	if (MetalFXUpscaler)
	{
		FlushRenderingCommands();
	}

	MetalFXUpscaler.Reset();
	SelectedUpscalerType = EMetalFXUpscalerType::None;
	UE_LOG(LogMetalFX, Log, TEXT("MetalFX Upscaling Module Shutdown"));
}

EMetalSupportDevice FMetalFXModule::GetMetalSupport() const
{
	return MetalSupport;
}

EMetalFXSupportReason FMetalFXModule::GetMetalFXSupportReason() const
{
	return MetalFXSupport;
}

EMetalFXUpscalerType FMetalFXModule::GetSupportedUpscalerType() const
{
	return SupportedUpscalerType;
}

FMetalFXUpscalerCore* FMetalFXModule::GetMetalFXUpscaler() const
{
#if METALFX_PLUGIN_ENABLED
	return MetalFXUpscaler.Get();
#endif
	return nullptr;
}

FMetalFXTemporalUpscalerCore* FMetalFXModule::GetMetalFXTemporalUpscaler()
{
#if METALFX_PLUGIN_ENABLED
	return GetTypedMetalFXCore<FMetalFXTemporalUpscalerCore>(GetMetalFXUpscaler(), EMetalFXUpscalerType::Temporal, TEXT("Temporal"));
#endif
	return nullptr;
}

FMetalFXSpatialUpscalerCore* FMetalFXModule::GetMetalFXSpatialUpscaler()
{
#if METALFX_PLUGIN_ENABLED
	return GetTypedMetalFXCore<FMetalFXSpatialUpscalerCore>(GetMetalFXUpscaler(), EMetalFXUpscalerType::Spatial, TEXT("Spatial"));
#endif
	return nullptr;
}

bool FMetalFXModule::IsMetalFXSupported() const
{
	const bool bMetalRHISupported = MetalSupport == EMetalSupportDevice::Supported;
	const bool bMetalFXRuntimeSupported = MetalFXSupport == EMetalFXSupportReason::Supported;
	return bMetalRHISupported && bMetalFXRuntimeSupported;
}

FMetalFXUpscalerCore* FMetalFXModule::CreateMetalFXUpscaler(EMetalFXUpscalerType RequestedType)
{
#if METALFX_PLUGIN_ENABLED
	check(IsInGameThread());
	check(!MetalFXUpscaler);

	switch (RequestedType)
	{
	case EMetalFXUpscalerType::Temporal:
		{
			MetalFXUpscaler = MakeUnique<FMetalFXTemporalUpscalerCore>();
			break;
		}
	case EMetalFXUpscalerType::Spatial:
		{
			MetalFXUpscaler = MakeUnique<FMetalFXSpatialUpscalerCore>();
			break;
		}
	default:
		{
			UE_LOG(LogMetalFX, Warning, TEXT("Ignoring invalid MetalFX Core mode request: %d"), static_cast<int32>(RequestedType));
			return nullptr;
		}
	}

	if (!MetalFXUpscaler)
	{
		return nullptr;
	}

	SelectedUpscalerType = RequestedType;
	MetalFXUpscaler->Initialize();

	UE_LOG(LogMetalFX, Log, TEXT("Created MetalFX Core for mode %d."), static_cast<int32>(SelectedUpscalerType));

	return MetalFXUpscaler.Get();
#else
	return nullptr;
#endif
}

void FMetalFXModule::HandlePostRHIInitialized()
{
	// Apply the startup CVars before listening for runtime activation changes.
	if (const UMetalFXSettings* Settings = GetDefault<UMetalFXSettings>())
	{
		ApplyMetalFXSettingsToCVars(*Settings);
	}

#if METALFX_PLUGIN_ENABLED
	constexpr const TCHAR* Help = TEXT("Initialize MetalFX for this session. Use 1 to initialize; omit the value to show its status. 0 is unsupported.");
	const FConsoleCommandWithArgsAndOutputDeviceDelegate InitializeHandler = FConsoleCommandWithArgsAndOutputDeviceDelegate::CreateRaw(this, &FMetalFXModule::HandleMetalFXInitializeCommand);
	IConsoleManager& ConsoleManager = IConsoleManager::Get();
	InitializeConsoleCommands[0] = ConsoleManager.RegisterConsoleCommand(TEXT("r.MetalFX.Initialize"), Help, InitializeHandler);
	InitializeConsoleCommands[1] = ConsoleManager.RegisterConsoleCommand(TEXT("r.MetalFX.Init"), Help, InitializeHandler);

	const bool bInitializeOnStartup = CVarMetalFXInitializeOnStartup.GetValueOnGameThread() ||
		FParse::Param(FCommandLine::Get(), TEXT("MetalFXInitializeOnStartup"));
	if (bInitializeOnStartup)
	{
		InitializeMetalFXRuntimeOnce();
	}
	if (IConsoleVariable* Enabled = CVarEnableMetalFX.AsVariable())
	{
		OnMetalFXEnabledChanged = Enabled->OnChangedDelegate().AddRaw(this, &FMetalFXModule::HandleMetalFXEnabledChanged);
		OnMetalFXUpscalerModeChanged = CVarMetalFXUpscalerMode.AsVariable()->OnChangedDelegate().AddRaw(this, &FMetalFXModule::HandleMetalFXActivationSettingsChanged);
		OnMetalFXEnableInEditorChanged = CVarEnableMetalFXInEditor.AsVariable()->OnChangedDelegate().AddRaw(this, &FMetalFXModule::HandleMetalFXActivationSettingsChanged);
		HandleMetalFXEnabledChanged(Enabled);
	}
	if (!bRuntimeInitializationAttempted)
	{
		UE_LOG(LogMetalFX, Log, TEXT("MetalFX runtime initialization deferred until r.MetalFX.Init 1 or r.MetalFX.Enabled 1."));
	}
#if PLATFORM_MAC && !UE_BUILD_SHIPPING
	ToggleTest = MakeUnique<FMetalFXToggleTest>();
#endif
#endif
}

void FMetalFXModule::InitializeMetalFXRuntimeOnce()
{
#if METALFX_PLUGIN_ENABLED
	check(IsInGameThread());
	if (bRuntimeInitializationAttempted)
	{
		return;
	}
	// Keep the result of the first attempt for the lifetime of the runtime.
	bRuntimeInitializationAttempted = true;
	if (!GDynamicRHI)
	{
		UE_LOG(LogMetalFX, Warning, TEXT("MetalFX requires an Apple Metal RHI."));
		return;
	}
	if (!IsMetalPlatform(GMaxRHIShaderPlatform))
	{
		UE_LOG(LogMetalFX, Warning, TEXT("MetalFX is unavailable because the active RHI is not Metal."));
		return;
	}
	MetalSupport = EMetalSupportDevice::Supported;

	SupportedUpscalerType = FMetalFXUpscalerCore::QuerySupportedUpscalerType();
	MetalFXSupport = FMetalFXUpscalerCore::QuerySupportReason(SupportedUpscalerType);
	if (MetalFXSupport != EMetalFXSupportReason::Supported)
	{
		UE_LOG(LogMetalFX, Verbose, TEXT("MetalFX activation is unavailable. SupportReason=%d."), static_cast<int32>(MetalFXSupport));
		return;
	}

	const FMetalFXUpscalerCore* Core = CreateMetalFXUpscaler(SupportedUpscalerType);
	if (!Core || !Core->IsInitialized())
	{
		UE_LOG(LogMetalFX, Error, TEXT("MetalFX is supported, but its upscaler Core could not be created."));
		return;
	}

	MetalFXViewExtension = FSceneViewExtensions::NewExtension<FMetalFXViewExtension>();
#endif
}

void FMetalFXModule::HandleMetalFXInitializeCommand(const TArray<FString>& Args, FOutputDevice& Output)
{
	check(IsInGameThread());
	if (Args.Num() == 1 && Args[0] == TEXT("0"))
	{
		Output.Log(TEXT("MetalFX initialization cannot be undone during this session. Use r.MetalFX.Enabled 0 to disable upscaling."));
		return;
	}
	if (!Args.IsEmpty())
	{
		if (Args.Num() != 1 || Args[0] != TEXT("1"))
		{
			Output.Log(TEXT("Usage: r.MetalFX.Init [1]"));
			return;
		}
		InitializeMetalFXRuntimeOnce();
	}

	if (!bRuntimeInitializationAttempted)
	{
		Output.Log(TEXT("MetalFX Initialize = 0 (not attempted)."));
	}
	else if (IsMetalFXSupported() && MetalFXUpscaler && MetalFXUpscaler->IsInitialized())
	{
		Output.Log(TEXT("MetalFX Initialize = 1 (ready)."));
	}
	else
	{
		Output.Log(TEXT("MetalFX Initialize = 1 (initialization unavailable or failed; see LogMetalFX)."));
	}
}

void FMetalFXModule::HandleMetalFXEnabledChanged(IConsoleVariable* Enabled)
{
	if (Enabled->GetBool())
	{
		InitializeMetalFXRuntimeOnce();
	}
	HandleMetalFXActivationSettingsChanged(Enabled);
}

void FMetalFXModule::HandleMetalFXActivationSettingsChanged(IConsoleVariable*)
{
#if METALFX_PLUGIN_ENABLED
	check(IsInGameThread());
	EligibleUpscalerType = EMetalFXUpscalerType::None;
	if (!CVarEnableMetalFX.GetValueOnGameThread())
	{
		UE_LOG(LogMetalFX, Verbose, TEXT("MetalFX activation skipped because r.MetalFX.Enabled is false."));
		return;
	}

	const bool bAllowedInEditor = !GIsEditor || CVarEnableMetalFXInEditor.GetValueOnGameThread();
	if (!bAllowedInEditor || !IsMetalFXSupported())
	{
		UE_LOG(LogMetalFX, Verbose, TEXT("MetalFX activation skipped because MetalFX is unsupported for this RHI or editor context."));
		return;
	}

	if (SelectedUpscalerType != EMetalFXUpscalerType::Temporal && SelectedUpscalerType != EMetalFXUpscalerType::Spatial)
	{
		UE_LOG(LogMetalFX, Verbose, TEXT("MetalFX activation skipped because the selected upscaler mode is Off or invalid."));
		return;
	}

	const EMetalFXUpscalerType RequestedType = static_cast<EMetalFXUpscalerType>(CVarMetalFXUpscalerMode.GetValueOnGameThread());
	if (RequestedType != SelectedUpscalerType)
	{
		UE_LOG(LogMetalFX, Verbose, TEXT("MetalFX activation skipped because UpscalerMode (%d) does not match the initialized Core type (%d)."),
			static_cast<int32>(RequestedType), static_cast<int32>(SelectedUpscalerType));
		return;
	}

	if (!MetalFXUpscaler || !MetalFXUpscaler->IsInitialized() || MetalFXUpscaler->GetUpscalerType() != RequestedType)
	{
		UE_LOG(LogMetalFX, Warning, TEXT("MetalFX activation skipped because the initialized Core is not %s."),
			RequestedType == EMetalFXUpscalerType::Temporal ? TEXT("Temporal") : TEXT("Spatial"));
		return;
	}

	EligibleUpscalerType = RequestedType;
#endif
}
