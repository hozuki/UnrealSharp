#include "CSAndroidPlatformHelpers.h"

#if PLATFORM_ANDROID
#include "Android/AndroidApplication.h"

#include <jni.h>
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#endif

bool FCSAndroidPlatformHelpers::LoadApkAssetToArray(const FString& AssetPath, TArray<uint8>& OutData)
{
	OutData.Reset();

#if PLATFORM_ANDROID
	JNIEnv* Env = FAndroidApplication::GetJavaEnv();
	if (!Env)
	{
		return false;
	}

	jobject Activity = FAndroidApplication::GetGameActivityThis();
	if (!Activity)
	{
		return false;
	}

	jclass ActivityClass = Env->GetObjectClass(Activity);
	jmethodID GetAssetsMethod = Env->GetMethodID(
		ActivityClass,
		"getAssets",
		"()Landroid/content/res/AssetManager;"
	);

	jobject JavaAssetManager = Env->CallObjectMethod(Activity, GetAssetsMethod);
	if (!JavaAssetManager)
	{
		return false;
	}

	AAssetManager* AssetManager = AAssetManager_fromJava(Env, JavaAssetManager);
	if (!AssetManager)
	{
		return false;
	}

	FTCHARToUTF8 Utf8Path(*AssetPath);

	AAsset* Asset = AAssetManager_open(
		AssetManager,
		Utf8Path.Get(),
		AASSET_MODE_STREAMING
	);

	if (!Asset)
	{
		return false;
	}

	const int64 Size = AAsset_getLength64(Asset);
	OutData.SetNumUninitialized(Size);

	int64 TotalRead = 0;
	while (TotalRead < Size)
	{
		const int32 ReadNow = AAsset_read(
			Asset,
			OutData.GetData() + TotalRead,
			Size - TotalRead
		);

		if (ReadNow <= 0)
		{
			AAsset_close(Asset);
			OutData.Reset();
			return false;
		}

		TotalRead += ReadNow;
	}

	AAsset_close(Asset);
	return true;
#else
	return false;
#endif
}
