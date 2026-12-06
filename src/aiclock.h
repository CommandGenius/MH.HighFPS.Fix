#pragma once
#include <stdint.h>
#include <math.h>

struct AiClock
{
	float    periodMs;
	float    acc;
	uint32_t clock;
	uint32_t lastGameTick;
	bool     advanced;

	void Init(float rateHz)
	{
		periodMs     = 1000.0f / rateHz;
		acc          = periodMs;
		clock        = 0;
		lastGameTick = 0;
		advanced     = true;
	}

	void OnAiFrame(uint32_t gameTick, uint32_t stepMs)
	{
		if ( gameTick != lastGameTick + 1 )
		{
			clock    = gameTick;
			acc      = periodMs;
			advanced = true;
		}
		else
		{
			acc += (float)stepMs;
			if ( acc >= periodMs )
			{
				acc -= periodMs;
				if ( acc > periodMs )
					acc = periodMs;
				++clock;
				advanced = true;
			}
			else
			{
				advanced = false;
			}
		}
		lastGameTick = gameTick;
	}
};

struct RateGate
{
	int64_t periodUs;
	int64_t acc;
	bool    open;

	void Init(float rateHz)
	{
		periodUs = (int64_t)(1000000.0 / rateHz);
		acc      = periodUs;
		open     = true;
	}

	void Advance(int64_t elapsedUs)
	{
		if ( elapsedUs < 0 )
			elapsedUs = 0;
		if ( elapsedUs > periodUs )
			elapsedUs = periodUs;
		acc += elapsedUs;
		if ( acc >= periodUs )
		{
			acc -= periodUs;
			if ( acc > periodUs )
				acc = periodUs;
			open = true;
		}
		else
		{
			open = false;
		}
	}
};

inline float FrameSpan(float stepSeconds, float rateHz)
{
	float n = stepSeconds * rateHz;
	if ( !(n > 0.0f) || n > 1.0f )
		n = 1.0f;
	if ( n < 0.02f )
		n = 0.02f;
	return n;
}

inline float ScaleBlend(float blend, float span)
{
	if ( !(blend > 0.0f) || blend >= 1.0f || span >= 1.0f )
		return blend;
	return 1.0f - powf(1.0f - blend, span);
}
