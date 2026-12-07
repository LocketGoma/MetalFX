#include "MetalFX.h"
#include "MetalFXHelper.h"
#include "MetalFXSpatialUpscalerCore.h"
#include "MetalFXSettings.h"
#include "MetalFXTemporalUpscalerCore.h"
#include "MetalFXUpscalerCore.h"
#include "MetalFXViewExtension.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "DynamicRHI.h"
#include "HAL/IConsoleManager.h"
#include "Misc/App.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "RenderingThread.h"
#include "RHIGlobals.h"

#if PLATFORM_MAC && !UE_BUILD_SHIPPING
#include "Containers/Ticker.h"
#include "HAL/PlatformTime.h"
#include "Misc/OutputDevice.h"
#include "SceneUtils.h"
#endif

DEFINE_LOG_CATEGORY(LogMetalFX);

#if METALFX_PLUGIN_ENABLED
static TAutoConsoleVariable<bool> CVarMetalFXRuntimeEnabled(
	TEXT("r.MetalFX.Runtime.Enabled"),
	true,
	TEXT("Allow MetalFX runtime initialization at startup. Restart to change. See r.MetalFX.Enable for runtime upscaling."),
	ECVF_ReadOnly);

static TAutoConsoleVariable<bool> CVarMetalFXRuntimeAllowCommandLine(
	TEXT("r.MetalFX.Runtime.AllowCommandLine"),
	false,
	TEXT("Allow -metalfxenable and -metalfxdisable to override MetalFX runtime initialization at startup."),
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

	// Honor higher-priority console variable settings when applying the project default.
	IConsoleVariable* Enabled = CVarEnableMetalFX.AsVariable();
	if ((Enabled->GetFlags() & ECVF_SetByMask) <= ECVF_SetByProjectSetting && Enabled->GetBool() != Settings.bEnabled)
	{
		Enabled->Set(Settings.bEnabled ? 1 : 0, ECVF_SetByProjectSetting);
	}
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

void FMetalFXModule::ShutdownModule()
{
#if PLATFORM_MAC && !UE_BUILD_SHIPPING
	ToggleTest.Reset();
#endif
	// Finalize Screen Percentage ownership. Production restores the activation
	// snapshot, while METALFX_DEBUG preserves the current test value.
	RestoreMetalFXScreenPercentage();

	// Stop new ViewExtension activation before destroying the module-owned Core.
	SelectedUpscalerType = EMetalFXUpscalerType::None;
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

EMetalFXUpscalerType FMetalFXModule::GetEligibleUpscalerType() const
{
	if (SelectedUpscalerType == EMetalFXUpscalerType::None || !CVarEnableMetalFX.GetValueOnGameThread() ||
		(GIsEditor && !CVarEnableMetalFXInEditor.GetValueOnGameThread()))
	{
		return EMetalFXUpscalerType::None;
	}

	const EMetalFXUpscalerType RequestedType = static_cast<EMetalFXUpscalerType>(CVarMetalFXUpscalerMode.GetValueOnGameThread());
	return RequestedType == SelectedUpscalerType ? SelectedUpscalerType : EMetalFXUpscalerType::None;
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

	MetalFXUpscaler->Initialize();
	return MetalFXUpscaler.Get();
#else
	return nullptr;
#endif
}

void FMetalFXModule::StartupModule()
{
	if (IsRunningCommandlet() || (!FApp::IsGame() && !GIsEditor))
	{
		return;
	}

	UE_LOG(LogMetalFX, Log, TEXT("MetalFX Upscaling Module Start"));
	if (const UMetalFXSettings* Settings = GetDefault<UMetalFXSettings>())
	{
		ApplyMetalFXSettingsToCVars(*Settings);
	}

#if METALFX_PLUGIN_ENABLED
	check(IsInGameThread());
	if (!GDynamicRHI || GUsingNullRHI)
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

	if (CVarMetalFXRuntimeAllowCommandLine.GetValueOnGameThread())
	{
		const TCHAR* CommandLine = FCommandLine::Get();
		if (FParse::Param(CommandLine, TEXT("metalfxenable")))
		{
			CVarMetalFXRuntimeEnabled.AsVariable()->Set(true, ECVF_SetByCommandline);
		}
		else if (FParse::Param(CommandLine, TEXT("metalfxdisable")))
		{
			CVarMetalFXRuntimeEnabled.AsVariable()->Set(false, ECVF_SetByCommandline);
		}
	}
	if (!CVarMetalFXRuntimeEnabled.GetValueOnGameThread())
	{
		UE_LOG(LogMetalFX, Log, TEXT("MetalFX runtime initialization is disabled for this session."));
		return;
	}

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

	SelectedUpscalerType = SupportedUpscalerType;
	UE_LOG(LogMetalFX, Log, TEXT("Created MetalFX Core for mode %d."), static_cast<int32>(SelectedUpscalerType));
	MetalFXViewExtension = FSceneViewExtensions::NewExtension<FMetalFXViewExtension>();

#if PLATFORM_MAC && !UE_BUILD_SHIPPING
	ToggleTest = MakeUnique<FMetalFXToggleTest>();
#endif
#endif
}
