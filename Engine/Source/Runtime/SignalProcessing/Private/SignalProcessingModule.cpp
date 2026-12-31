// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SignalProcessingModule.h"
#include "Modules/ModuleManager.h"
#include "Features/IModularFeatures.h"
#include "DSP/FFTAlgorithm.h"
#include "DSP/ConvolutionAlgorithm.h"
#include "DSP/AudioFFT.h"
#include "VectorFFT.h"
#include "UniformPartitionConvolution.h"

namespace Audio
{
	class FSignalProcessingModule : public IModuleInterface
	{
#if !defined(UE_WITH_AUDIO) || UE_WITH_AUDIO
		FVectorFFTFactory VectorFFTAlgorithmFactory;

		FUniformPartitionConvolutionFactory UniformPartitionConvolutionFactory;
#endif

	public:

		virtual void StartupModule() override
		{
#if !defined(UE_WITH_AUDIO) || UE_WITH_AUDIO
			// FFT factories to register
			IModularFeatures::Get().RegisterModularFeature(IFFTAlgorithmFactory::GetModularFeatureName(), &VectorFFTAlgorithmFactory);

			// Convolution factories to register
			IModularFeatures::Get().RegisterModularFeature(IConvolutionAlgorithmFactory::GetModularFeatureName(), &UniformPartitionConvolutionFactory);
#endif
		}

		virtual void ShutdownModule() override
		{
#if !defined(UE_WITH_AUDIO) || UE_WITH_AUDIO
			// FFT Factories to unregister
			IModularFeatures::Get().UnregisterModularFeature(IFFTAlgorithmFactory::GetModularFeatureName(), &VectorFFTAlgorithmFactory);

			// Convolution factories to unregister
			IModularFeatures::Get().UnregisterModularFeature(IConvolutionAlgorithmFactory::GetModularFeatureName(), &UniformPartitionConvolutionFactory);
#endif
		}
	};
}

DEFINE_LOG_CATEGORY(LogSignalProcessing);

IMPLEMENT_MODULE(Audio::FSignalProcessingModule, SignalProcessing);
