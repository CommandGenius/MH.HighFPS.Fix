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

struct StepSmoother
{
	double history[32];
	int    count;
	int    next;
	int    outliers;
	double debt;

	void Reset()
	{
		count    = 0;
		next     = 0;
		outliers = 0;
		debt     = 0.0;
	}

	void Push(double measured)
	{
		history[next] = measured;
		next = (next + 1) % 32;
		if ( count < 32 )
			++count;
	}

	double Mean() const
	{
		double sum = 0.0;
		for ( int i = 0; i < count; ++i )
			sum += history[i];
		return sum / count;
	}

	double Next(double measured)
	{
		if ( count >= 4 )
		{
			const double usual = Mean();
			if ( measured > usual * 1.75 + 0.001 || measured < usual * 0.3 )
			{
				if ( ++outliers >= 4 )
				{
					Reset();
					Push(measured);
				}
				return measured;
			}
		}
		outliers = 0;
		Push(measured);
		if ( count < 4 )
			return measured;

		const double usual = Mean();
		double step = usual + debt / 32.0;
		if ( step < usual * 0.75 )
			step = usual * 0.75;
		if ( step > usual * 1.25 )
			step = usual * 1.25;
		debt += measured - step;
		if ( debt > 0.05 )
			debt = 0.05;
		if ( debt < -0.05 )
			debt = -0.05;
		return step;
	}
};

inline double KeepForFrame(double keep, double span)
{
	if ( !(keep > 0.0) || !(keep < 1.0) )
		return keep;
	return pow(keep, span);
}

inline double PartForFrame(double part, double span)
{
	if ( !(part > 0.0) || !(part < 1.0) )
		return part;
	return 1.0 - pow(1.0 - part, span);
}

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
