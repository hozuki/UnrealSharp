#pragma once

#include "CoreMinimal.h"

class FCSAndroidPlatformHelpers
{
public:
	static bool LoadApkAssetToArray(const FString& AssetPath, TArray<uint8>& OutData);
};
