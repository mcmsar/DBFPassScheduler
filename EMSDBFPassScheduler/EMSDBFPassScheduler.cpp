/*********************************************************************
*	              Copyright (c) 2011 by EMS Technologies, Inc.,
*										All rights reserved
*	This program is unpublished software and contains the trade secrets
*	and confidential information of EMS Technologies, Inc.  It may not be 
* reproduced in whole or in part, in any form or by any means whatsoever 
* without the express written permission of EMS Technologies, Inc.
*
********************************************************************/

/*******************************************************************

  Revision Record

	$Log:
	$
********************************************************************/


#pragma warning(disable:4786)
#pragma warning( disable:4503)

#include <windows.h>
#include <stdio.h> // debug
#include <iostream>
#include <algorithm>
#include <map>
#include <memory>
#include <set>

#include "ESecDesc.h"

#include <xercesc/util/PlatformUtils.hpp>

#include "emscmreg.h"
#include "aobjbase.h"

#include "EMSDBFPassScheduler.h"
#include "Version.h"
#include "emsvectr.h"
#include "DBFNullPointing.h"
#include "logclient.h"
#include "emsconfg.h"
#include "configurationaccessor.h"
#include "emsexcpt.h"
#include "leosite.h"
#include "emsconst.h"
#include "LogHelper.h"
#include "DBFPSConfig.h"

const TCHAR c_szServiceName[] = TEXT("TSIDBFPassScheduler");
const TCHAR c_szComponent[]		= TEXT("TSI DBF Pass Scheduler Service");
const TCHAR c_szDescription[]	= TEXT("TSIDBFPassScheduler");

const ULONG c_ulTimeoutInterval	= 1000 * 10;// every 1 minute
const ULONG c_ulSleepInterval	= 	250;
const ULONG c_ulShutdownWait		= 500; // wait one half (1/2) second

const double c_dTimeSpan = 20.0; // 10 hours

CEMSDBFSchedulerService::CEMSDBFSchedulerService() : m_dwRegister(0), m_ulMinObjCount(0), m_bStopEnabled(FALSE),
								m_hEventSignal(INVALID_HANDLE_VALUE), m_hEventStop(INVALID_HANDLE_VALUE)		
{
	m_dTimeSpan = c_dTimeSpan;
	m_LastGenTime.intTime = 0L;
	m_ulPlates = 0;
	m_ulLutId = 0;

	m_hEventSignal = CreateEvent( NULL, FALSE, FALSE, NULL );

	m_hEventStop = CreateEvent( NULL, FALSE, FALSE, NULL );
}

CEMSDBFSchedulerService::~CEMSDBFSchedulerService()
{
	if ( m_hEventStop != INVALID_HANDLE_VALUE )
	{
		CloseHandle( m_hEventStop );
		m_hEventStop = INVALID_HANDLE_VALUE;
	}

	if ( m_hEventSignal != INVALID_HANDLE_VALUE )
	{
		CloseHandle( m_hEventSignal );
		m_hEventSignal = INVALID_HANDLE_VALUE;
	}

	_ReleaseObjects();
}

void	
CEMSDBFSchedulerService::_ReleaseObjects( void )
{
}

void	
CEMSDBFSchedulerService::_DoIdle()
{
	if( _TimeToGeneratePassSched() )
	{
		// generate starting the next hour but set the last time to hh:10.
		CEMSTime oTempTime = m_oSysTime.GetTime();
		EMSTIMEFIELDS tmTimeFields;
		oTempTime.GetTime( &tmTimeFields );

		CEMSTime  oCurrentTime( tmTimeFields.nYear, tmTimeFields.nMonth, tmTimeFields.nDay, tmTimeFields.nHour );
		
		m_LastGenTime = oCurrentTime;
		oTempTime.SetTimeNano(m_LastGenTime.intTime);
		m_LastGenTime = oTempTime.AddMinutes(10.0);

		CEMSTime  oStartTime = oCurrentTime;
		CEMSTime  oEndTime = oCurrentTime;

		oEndTime.AddHours(23.0);

		FILE *lpTraceFILE =  CDBFPSConfig::Instance().OpenTraceLog();
		if (lpTraceFILE)
		{
			// Build stamp on every schedule block as well as at startup: trace
			// pruning can drop the startup line, but keeps whole blocks. It goes
			// after the date, which is all _ParseTraceAnchorDate reads.
			fprintf(lpTraceFILE,"Generating new pass schedule : %4d/%2d/%2d %2d:%2d:%2d  [%s %s]\n",
				tmTimeFields.nYear, tmTimeFields.nMonth, tmTimeFields.nDay,
				tmTimeFields.nHour, tmTimeFields.nMinute, tmTimeFields.nSecond,
				DBF_PASS_SCHEDULER_VERSION, BUILD_GIT_HASH );
			fclose(lpTraceFILE);
		}

		_GenerateNewPassSched( oStartTime, oEndTime );
	}
}

bool 
CEMSDBFSchedulerService::_TimeToGeneratePassSched()
{
	bool bRet = false;
	if( 0 == m_LastGenTime.intTime )
	{
		bRet = true;
	}
	else
	{
		// check one hour.
		CEMSTime oCurrentTime = m_oSysTime.GetTime();
		CEMSTime oNext(m_LastGenTime);
		oNext.AddHours(1.0);
		EMSTIME tmNext = oNext;
		EMSTIME tmCurrent = oCurrentTime;

		if( tmCurrent.intTime >= tmNext.intTime )
		{
			bRet = true;
		}
	}
	return bRet;
}

bool elevation_sorter(EMSDBFAZEL const& lhs, EMSDBFAZEL const& rhs) {
	//return lhs.degSatElevation > rhs.degSatElevation;
	return lhs.degPlateElevation > rhs.degPlateElevation;
}

// Splits a combiner's <constellation> value (e.g. "BEIDOU,GLONASS") into a
// primary constellation name and an optional secondary (fallback) name.
static void _SplitConstellationNames( const std::string& szConfigured, std::string& szPrimary, std::string& szSecondary )
{
	size_t nComma = szConfigured.find(',');

	std::string szFirst  = ( nComma == std::string::npos ) ? szConfigured : szConfigured.substr(0, nComma);
	std::string szSecond  = ( nComma == std::string::npos ) ? std::string() : szConfigured.substr(nComma + 1);

	// trim whitespace
	const char* szWhitespace = " \t\r\n";
	size_t nStart = szFirst.find_first_not_of(szWhitespace);
	size_t nEnd   = szFirst.find_last_not_of(szWhitespace);
	szPrimary = ( nStart == std::string::npos ) ? std::string() : szFirst.substr(nStart, nEnd - nStart + 1);

	nStart = szSecond.find_first_not_of(szWhitespace);
	nEnd   = szSecond.find_last_not_of(szWhitespace);
	szSecondary = ( nStart == std::string::npos ) ? std::string() : szSecond.substr(nStart, nEnd - nStart + 1);
}

std::vector<EMSDBFPASATCFG>&
CEMSDBFSchedulerService::_GetSatVectorForConstellation( const std::string& szConstellationName )
{
	static std::vector<EMSDBFPASATCFG> s_vectEmpty;

	if ( szConstellationName == "BEIDOU" )       return m_vectBeidouSats;
	else if ( szConstellationName == "GALILEO" ) return m_vectGalileoSats;
	else if ( szConstellationName == "LEO" )     return m_vectLeoSats;
	else if ( szConstellationName == "GLONASS" ) return m_vectGlonassSats;

	return s_vectEmpty;
}

// Elevation thresholds a satellite must clear to actually be scheduled. These used
// to be compile-time constants here; they now come from <satminelevation>,
// <satmaxelevation>, <plateminelevationleo> and <plateminelevationmeo> on the plate
// in DBFPassSchedule.xml, defaulted in CEMSDBFPassScheduleCfg to the values that
// were hardcoded. The satellite elevation window can additionally be set per class
// with <satmin/maxelevationleo> and <satmin/maxelevationmeo>. This is the single implementation of the criteria, so the fallback
// decision in _HasSchedulableSatellite and the real bPassOK decision below cannot
// drift apart.
static bool _IsSchedulable( const EMSDBFAZEL& azel, const EMSDBFPLATECFG& plateCfg )
{
	// Thresholds by constellation class. Ids between 200 and 400 match neither
	// class and are never schedulable here.
	float fSatMinElevation, fSatMaxElevation, fPlateMinElevation;
	if ( azel.ulSatID < 200 )
	{
		fSatMinElevation   = plateCfg.fSatMinElevationLEO;
		fSatMaxElevation   = plateCfg.fSatMaxElevationLEO;
		fPlateMinElevation = plateCfg.fPlateMinElevationLEO;
	}
	else if ( azel.ulSatID > 400 )
	{
		fSatMinElevation   = plateCfg.fSatMinElevationMEO;
		fSatMaxElevation   = plateCfg.fSatMaxElevationMEO;
		fPlateMinElevation = plateCfg.fPlateMinElevationMEO;
	}
	else
	{
		return false;
	}

	// Satellite elevation above the local horizon. The upper bound is a site
	// blockage limit, not a geometry one.
	if ( ( azel.degSatElevation <= fSatMinElevation )
		|| ( azel.degSatElevation >= fSatMaxElevation ) )
	{
		return false;
	}

	// Floor on the angle off the plate boresight.
	return azel.degPlateElevation > fPlateMinElevation;
}

// True if at least one entry in aAzEls would actually clear the bPassOK criteria
// used below -- i.e. would really be scheduled, not merely above the site/plate's
// much looser pipeline cutoff used to populate aAzEls in the first place.
static bool _HasSchedulableSatellite( const EMSDBFAZEL* aAzEls, ULONG ulActual, const EMSDBFPLATECFG& plateCfg )
{
	for ( ULONG i = 0; i < ulActual; i++ )
	{
		if ( _IsSchedulable( aAzEls[i], plateCfg ) ) return true;
	}
	return false;
}

//---------------------------------------------------------------------------
// Pass schedule generation across all plates
//
// Every (plate, combiner) pair is a CombinerRun. All runs are stepped through
// the same second together -- time is the outer loop, not the inner one -- so
// that each second can be decided for the whole site at once:
//
//   1. Each run computes the satellites in view of its plate (the same pointing
//      pipeline as before: site az/el, LEO/MEO filter, plate az/el and window,
//      constellation choice, DBF phases), sorted by descending plate elevation.
//   2. With <PlateArbitration> on, every satellite that clears _IsSchedulable on
//      at least one run is given to exactly ONE run: the one that sees it
//      highest above its plate face (nearest boresight, so the most gain). The
//      run that had it the previous second gets <HandoverMarginDeg> added to its
//      score, so a satellite near a sector boundary is not handed back and forth
//      every second. A run already holding MaxSatellites takes no more, and the
//      satellite falls through to its next-best run -- that overflow is what
//      lets a busy plate's neighbours pick up satellites it cannot.
//   3. A run whose primary constellation ended up with nothing (none in view, or
//      all owned elsewhere) tries its secondary constellation, which is
//      arbitrated the same way against what is already owned.
//   4. Each run writes its owned satellites, in descending plate elevation, and
//      -- with <WriteNullOnlyRecords> on -- a DBF_PASSREC_NULL_ONLY record for
//      every other satellite of the same constellation in its view, so its
//      collector can null rather than beamform it.
//
// With arbitration off, step 2 lets every run take its own schedulable
// satellites (up to MaxSatellites) regardless of the others, and the secondary
// fallback is decided before arbitration exactly as it used to be. That is the
// old behaviour, apart from the cap now being applied after the schedulability
// test rather than before it (see _Arbitrate).
//
// Nothing here changes the record layout: EMSDBFPASSRECORD2 is still 320 bytes.
//---------------------------------------------------------------------------

namespace
{
	// Everything one combiner needs for the whole run, plus its state for the
	// second being generated.
	struct CombinerRun
	{
		ULONG                               nPlate;		// index into vectDbfPlate and m_vectPlates
		const EMSDBFPLATECFG*               pPlateCfg;
		const EMSDBFCOMBINERCFG*            pCombiner;
		const EMSDBFARRAY*                  pPlate;
		EMSDBFPASITELOCATIONCFG             siteLocation;

		std::string                         szPrimary;
		std::string                         szSecondary;
		std::vector<EMSDBFPASATCFG>         vectPrimarySats;
		std::vector<EMSDBFPASATCFG>         vectSecondarySats;
		std::unique_ptr<CDBFPointingAngles> pPA;
		std::unique_ptr<CDBFPointingAngles> pPASecondary;
		std::unique_ptr<CEMSDBFDataMgr>     pWriter;		// this combiner's BIN/CSV files

		// This second.
		std::vector<EMSDBFAZEL>             vInView;		// descending plate elevation
		ULONG                               ulInViewRaw;	// pipeline count, before sorting/filtering
		bool                                bSecondary;	// vInView is the secondary constellation
		std::vector<bool>                   vOwned;		// parallel to vInView
		ULONG                               ulOwned;

		bool IsFixedPoint() const { return pPlate->wFixedPointNumber > 0; }
		bool HasSecondary() const { return !szSecondary.empty() && !IsFixedPoint(); }
		CDBFPointingAngles& ActivePA() { return bSecondary ? *pPASecondary : *pPA; }
		const std::vector<EMSDBFPASATCFG>& ActiveSats() const { return bSecondary ? vectSecondarySats : vectPrimarySats; }
		const std::string& ActiveConstellation() const { return bSecondary ? szSecondary : szPrimary; }
		WORD PlateId() const { return pPlateCfg->wPlateId; }
		WORD CombinerId() const { return pCombiner->wCombinerId; }

		void SetInView( std::vector<EMSDBFAZEL>& v, ULONG ulRaw, bool bIsSecondary )
		{
			vInView.swap( v );
			ulInViewRaw = ulRaw;
			bSecondary  = bIsSecondary;
			vOwned.assign( vInView.size(), false );
			ulOwned     = 0;
		}
	};

	typedef std::vector< std::unique_ptr<CombinerRun> > CombinerRuns;
}

// Satellites take part in arbitration; the fixed-point "satellites" (ID 0) and
// the sun vector (999) belong to the run that produced them.
static bool _IsArbitrated( ULONG ulSatID )
{
	return ulSatID != 0 && ulSatID != 999;
}

static bool _HasSchedulable( const std::vector<EMSDBFAZEL>& v, const EMSDBFPLATECFG& plateCfg )
{
	return !v.empty() && _HasSchedulableSatellite( &v[0], (ULONG) v.size(), plateCfg );
}

// The pointing pipeline for one constellation of one combiner at timeNow. vOut
// gets the satellites in view of the plate, sorted by descending plate
// elevation; the return value is the pipeline's own count (ulActual), which is
// what picks the frequency-domain process for a lone LEO satellite.
static ULONG _ComputeInView( CDBFPointingAngles& oPA, const EMSDBFARRAY& plate, EMSTIME timeNow,
							 std::vector<EMSDBFAZEL>& vOut )
{
	vOut.assign( culMaxSats, EMSDBFAZEL() );
	memset( &vOut[0], 0, sizeof(EMSDBFAZEL) * culMaxSats );

	ULONG ulActual = 0;

	if ( plate.wFixedPointNumber > 0 )
	{
		oPA.GetFixedPointSched( &vOut[0], &ulActual );
	}
	else
	{
		oPA.GetSatelliteAZELs( timeNow, &vOut[0], &ulActual );
		oPA.CheckLEOMEO( &vOut[0], &ulActual );
		oPA.GetPlateAZELs( &vOut[0], &ulActual );
		oPA.GetConstellationAZELs( &vOut[0], &ulActual );
		oPA.GetDBFPhase( &vOut[0], &ulActual );
	}

	if ( ulActual > culMaxSats ) ulActual = culMaxSats;
	vOut.resize( ulActual );
	std::stable_sort( vOut.begin(), vOut.end(), &elevation_sorter );

	return ulActual;
}

// Hands out satellites for one round. vWhich lists the runs taking part; each
// keeps whatever it already owns.
//
// Only satellites passing _IsSchedulable compete, and the MaxSatellites cap
// applies to what is actually scheduled. The old code capped first and tested
// second, so a satellite that failed the test (above the site blockage limit,
// say) still used up one of the slots and pushed a schedulable one out.
//
// bExclusive (arbitration on): claims from every run are ranked together by
// plate elevation, plus dMargin for the run that owned the satellite the
// previous second, and taken best first; a satellite already owned, or a run
// already full, is skipped. Ties keep config order, so the earlier plate and
// combiner win. mapOwner records who got each satellite.
//
// !bExclusive (arbitration off): each run simply takes its own best ulCap.
static void _Arbitrate( CombinerRuns& vRuns, const std::vector<size_t>& vWhich, bool bExclusive,
						double dMargin, ULONG ulCap,
						const std::map<ULONG, size_t>& mapPrevOwner, std::map<ULONG, size_t>& mapOwner )
{
	struct Claim { size_t nRun; size_t nCand; double dScore; };
	std::vector<Claim> vClaims;

	for ( size_t w = 0; w < vWhich.size(); w++ )
	{
		const size_t n = vWhich[w];
		CombinerRun& run = *vRuns[n];

		for ( size_t i = 0; i < run.vInView.size(); i++ )
		{
			const EMSDBFAZEL& azel = run.vInView[i];
			if ( run.vOwned[i] || !_IsSchedulable( azel, *run.pPlateCfg ) )
				continue;

			double dScore = azel.degPlateElevation;
			if ( bExclusive && _IsArbitrated( azel.ulSatID ) )
			{
				if ( mapOwner.count( azel.ulSatID ) )
					continue;		// taken in an earlier round

				std::map<ULONG, size_t>::const_iterator it = mapPrevOwner.find( azel.ulSatID );
				if ( it != mapPrevOwner.end() && it->second == n )
					dScore += dMargin;
			}

			Claim c = { n, i, dScore };
			vClaims.push_back( c );
		}
	}

	if ( bExclusive )
	{
		std::stable_sort( vClaims.begin(), vClaims.end(),
			[]( const Claim& a, const Claim& b ) { return a.dScore > b.dScore; } );
	}

	for ( size_t c = 0; c < vClaims.size(); c++ )
	{
		CombinerRun& run = *vRuns[ vClaims[c].nRun ];
		if ( run.ulOwned >= ulCap )
			continue;

		const ULONG ulSatID = run.vInView[ vClaims[c].nCand ].ulSatID;
		if ( bExclusive && _IsArbitrated( ulSatID ) )
		{
			if ( mapOwner.count( ulSatID ) )
				continue;
			mapOwner[ ulSatID ] = vClaims[c].nRun;
		}

		run.vOwned[ vClaims[c].nCand ] = true;
		run.ulOwned++;
	}
}

// The fields every record for azel carries, owned or null-only.
static void _FillCommonRecord( const CombinerRun& run, const EMSDBFAZEL& azel, EMSTIME timeNow,
							   ULONG ulLutId, EMSDBFPASSRECORD2& rec )
{
	memset( &rec, 0, sizeof(EMSDBFPASSRECORD2) );

	rec.timestamp  = timeNow;
	rec.ulLutID    = ulLutId;
	rec.wPlateID   = run.PlateId();
	rec.wAntennaID = run.CombinerId();
	rec.ulSatID    = azel.ulSatID;
	rec.ulPassID   = azel.ulPassID;

	const std::vector<EMSDBFPASATCFG>& vSats = run.ActiveSats();
	for ( size_t s = 0; s < vSats.size(); s++ )
	{
		if ( vSats[s].ulSatId == azel.ulSatID )
		{
			// Config carries MHz as a double; the record carries whole Hz.
			rec.ulDownFrequencyHz = EMSDBF_HZ_FROM_MHZ( vSats[s].fFrequency );
			rec.wPolarization     = ( vSats[s].szPolarisation == "RHCP" ) ? 1 : 0;
			break;
		}
	}

	rec.fAzimuth        = (float) azel.degSatAzimuth;
	rec.fElevation      = (float) azel.degSatElevation;
	rec.fPlateAzimuth   = (float) azel.degPlateAzimuth;
	rec.fPlateElevation = (float) azel.degPlateElevation;
	memcpy( &rec.timeCoord, &azel.timeCoord, sizeof(EMSTIMECOORD) );

	// RR the number of channels is one more than the number of cells
	for ( ULONG k = 0; ( k < (ULONG) run.pPlate->wCellNumber + 1 ) && ( k < DBF_MAX_CHANNELS ); k++ )
	{
		float fPhaseAngle = atan2( azel.acmplxPhase[k].im, azel.acmplxPhase[k].re );
		rec.fPhase[k] = fPhaseAngle * c_dRadToDeg;
	}
}

// Reference beacon for an owned record: stamps the beacon due this second, if
// any, and its predicted FOA/TOA through this satellite. Unchanged from the
// per-combiner loop this replaced.
static void _ApplyRefBeacon( CombinerRun& run, CEMSDBFDataMgr& oRefBeacons, EMSTIME timeNow, EMSDBFPASSRECORD2& rec )
{
	if ( !oRefBeacons.CheckRefBeacon( &rec ) )
		return;

	CEMSCoordSystem oCoord;
	EMSTIMECOORD timeCoord;
	EMSRANGERATE UPRangeRate;
	EMSRANGERATE DOWNRangeRate;
	double dConstellationFrequency;
	double dWaveLength;

	CDBFPointingAngles& oPA = run.ActivePA();

	EMSVECTOR refPosition  = oCoord.ToEarthFixed( rec.RefLocation );
	EMSVECTOR sitePosition = oCoord.ToEarthFixed( run.siteLocation.locnAntenna );

	oPA.GetSatelliteVectorEF( timeNow, rec.ulSatID, &timeCoord );

	// Check Reference Beacon visibility
	EMSVECTOR vDiff = CEMSVector::Sub( timeCoord.coord.radius, refPosition );
	vDiff = CEMSVector::Normalize( vDiff );
	EMSVECTOR vTemp = CEMSVector::Normalize( refPosition );
	float fCosElevation = CEMSVector::DotProduct( vDiff, vTemp );
	rec.fBeaconElevation = asin( fCosElevation ) * c_dRadToDeg;

	if ( rec.fBeaconElevation > 0.0 )
	{
		timeCoord.coordSystem = COORDSYS_EarthFixed;
		CEMSRangeRate::Calculate( refPosition, &timeCoord, 1, &UPRangeRate );
		CEMSRangeRate::Calculate( sitePosition, &timeCoord, 1, &DOWNRangeRate );

		rec.fTOA = ( UPRangeRate.fRange + DOWNRangeRate.fRange ) / c_dVelocityOfLight;

		double dV = DOWNRangeRate.fRangeRate / c_dVelocityOfLight;

		double dNominalUpFreq = (double) rec.fRefTxFrequency + 406.0e6;
		float fUpDoppler = ( dNominalUpFreq / ( 1.0 + UPRangeRate.fRangeRate / c_dVelocityOfLight ) - dNominalUpFreq );

		oPA.GetConstellation( rec.ulSatID, &dWaveLength, &dConstellationFrequency );

		float fDownFrequency = dConstellationFrequency + (double)( rec.fRefTxFrequency - 50000.0 + fUpDoppler );

		float fDownDoppler = -( 1.0 - sqrt( ( 1.0 - dV ) / ( 1.0 + dV ) ) ) * fDownFrequency;

		rec.fFOA = rec.fRefTxFrequency + fDownDoppler + fUpDoppler;
	}
	else
	{
		// Beacon is below this satellite's horizon, so there is no FOA or TOA to
		// compute. CheckRefBeacon has already stamped the beacon id, message,
		// location and transmit frequency into the record, and leaving them there
		// publishes a beacon with fFOA and fTOA still at zero -- indistinguishable
		// downstream from a measured zero. Put the record back into the "no beacon
		// this second" state instead. fBeaconElevation is deliberately left as
		// computed: it is what says why the beacon was dropped.
		CEMSDBFDataMgr::ClearRefBeacon( &rec );
	}
}

static void _FormatTime( EMSTIME t, char* szOut, size_t nOut )
{
	CEMSTime oTime = t;
	EMSTIMEFIELDS tf;
	oTime.GetTime( &tf );
	_snprintf_s( szOut, nOut, _TRUNCATE, "%04d/%02d/%02d %02d:%02d:%02d",
		tf.nYear, tf.nMonth, tf.nDay, tf.nHour, tf.nMinute, tf.nSecond );
}

// Seconds generated, but not written, before startTime when arbitration is on.
// Each hourly run rewrites the files from the top of the current hour, and
// handover hysteresis depends on who owned a satellite the second before, so
// without a lead-in every hour file would start from a cold ownership state
// and could hand a satellite over at hh:00:00 for no reason.
static const LONGLONG cs_llArbitrationWarmupSec = 300;

// The collector keeps at most this many nulling directions per second
// (DBF_MAX_NULL_CONSTRAINTS in the collector's emsDBFtypes.h), owned satellites
// first, so null-only records beyond it would only be discarded there.
static const ULONG cs_ulMaxNullDirections = 12;

void
CEMSDBFSchedulerService::_GenerateNewPassSched( EMSTIME startTime, EMSTIME endTime )
{
	CDBFPSConfig& cfg = CDBFPSConfig::Instance();
	const bool   cbArbitrate = cfg.PlateArbitration();
	const double cdMargin    = cfg.HandoverMarginDeg();
	const bool   cbNullOnly  = cfg.WriteNullOnlyRecords();
	const ULONG  culCap      = cfg.MaxSatellites();

	// Everything per plate - acceptance window, scheduling thresholds, location and
	// combiners - lives in DBFPassSchedule.xml, not in the plate file that SetPlate()
	// below comes from. All of it is taken from this plate's own entry.
	// m_ulPlates is this vector's own size, so the index is in range; the guard only
	// covers a malformed config.
	const std::vector<EMSDBFPLATECFG>& vectPlateCfg = m_oDBFPassSchedCfg.GetDbfPassScheduleCfg().vectDbfPlate;

	CombinerRuns vRuns;
	ULONG ulPlatesUsed = 0;

	for ( ULONG nPlate = 0; nPlate < m_ulPlates; nPlate++ )
	{
		if ( nPlate >= vectPlateCfg.size() ) continue;

		// No plate geometry was loaded for this plate - its file was missing or
		// unreadable in both formats (ReadDBFPlateConfigFromXML logs which and why).
		// SetPlate() below copies m_vectPlates[nPlate] wholesale, so indexing an
		// empty vector here was an access violation in VCRUNTIME140 on every start.
		if ( nPlate >= m_vectPlates.size() || nPlate >= m_vectPlateLoaded.size() || !m_vectPlateLoaded[nPlate] )
		{
			FILE* lpTrace = cfg.OpenTraceLog();
			if ( lpTrace )
			{
				fprintf( lpTrace,
					"*** Plate %lu: no plate configuration loaded from '%s' - skipping pass schedule "
					"generation for this plate (see the DBF PLATE lines above) ***\n",
					nPlate + 1, vectPlateCfg[nPlate].szPlateCfgFile.c_str() );
				fclose( lpTrace );
			}
			continue;
		}

		const EMSDBFPLATECFG& plateCfg = vectPlateCfg[nPlate];
		ulPlatesUsed++;

		for ( size_t nComb = 0; nComb < plateCfg.vectDbfCombiner.size(); nComb++ )
		{
			std::unique_ptr<CombinerRun> pRun( new CombinerRun() );
			CombinerRun& run = *pRun;

			run.nPlate      = nPlate;
			run.pPlateCfg   = &plateCfg;
			run.pCombiner   = &plateCfg.vectDbfCombiner[nComb];
			run.pPlate      = &m_vectPlates[nPlate];
			run.ulInViewRaw = 0;
			run.bSecondary  = false;
			run.ulOwned     = 0;

			memset( &run.siteLocation, 0, sizeof(EMSDBFPASITELOCATIONCFG) );
			run.siteLocation.ulLutId = m_ulLutId;
			memcpy( &run.siteLocation.locnAntenna, &plateCfg.plateLocation, sizeof(EMSLOCATION) );

			// The <constellation> value may name a single constellation ("BEIDOU") or a
			// primary and fallback pair ("BEIDOU,GLONASS"). When no primary satellite is
			// available at a given time step, the fallback constellation is tried instead.
			_SplitConstellationNames( run.pCombiner->szConstellation, run.szPrimary, run.szSecondary );
			run.vectPrimarySats = _GetSatVectorForConstellation( run.szPrimary );

			run.pPA.reset( new CDBFPointingAngles() );
			run.pPA->Initialize( run.vectPrimarySats, run.siteLocation );
			run.pPA->SetPlate( &m_vectPlates[nPlate] );
			run.pPA->SetPlateLimits( plateCfg.fPlateMinElevation, plateCfg.fPlateMinAzimuth, plateCfg.fPlateMaxAzimuth );

			if ( !run.szSecondary.empty() )
			{
				run.vectSecondarySats = _GetSatVectorForConstellation( run.szSecondary );
				run.pPASecondary.reset( new CDBFPointingAngles() );
				run.pPASecondary->Initialize( run.vectSecondarySats, run.siteLocation );
				run.pPASecondary->SetPlate( &m_vectPlates[nPlate] );
				run.pPASecondary->SetPlateLimits( plateCfg.fPlateMinElevation, plateCfg.fPlateMinAzimuth, plateCfg.fPlateMaxAzimuth );
			}

			run.pWriter.reset( new CEMSDBFDataMgr() );
			run.pWriter->Initialize();

			vRuns.push_back( std::move( pRun ) );
		}
	}

	{
		FILE* lpTrace = cfg.OpenTraceLog();
		if ( lpTrace )
		{
			fprintf( lpTrace,
				"Scheduling %u combiner(s) on %lu plate(s): PlateArbitration=%s HandoverMarginDeg=%.1f "
				"MaxSatellites=%lu WriteNullOnlyRecords=%s\n",
				(unsigned) vRuns.size(), ulPlatesUsed, cbArbitrate ? "true" : "false", cdMargin,
				culCap, cbNullOnly ? "true" : "false" );
			for ( size_t n = 0; n < vRuns.size(); n++ )
			{
				const CombinerRun& run = *vRuns[n];
				fprintf( lpTrace, "  plate %u combiner %u: %s%s%s -> %s\n",
					run.PlateId(), run.CombinerId(), run.szPrimary.c_str(),
					run.szSecondary.empty() ? "" : " then ", run.szSecondary.c_str(),
					run.pCombiner->szIpAddress.c_str() );
			}
			fclose( lpTrace );
		}
	}

	if ( vRuns.empty() )
		return;

	std::vector<size_t> vAllRuns( vRuns.size() );
	for ( size_t n = 0; n < vRuns.size(); n++ ) vAllRuns[n] = n;

	std::map<ULONG, size_t> mapPrevOwner;	// satellite -> run, previous second
	std::set<ULONG>         setPrevUnscheduled;
	std::vector<EMSDBFAZEL> vScratch;

	EMSTIME timeNow = startTime;
	if ( cbArbitrate )
		timeNow.intTime -= cs_llArbitrationWarmupSec * c_iNanoSecsPerSec;

	int nCurrentHour = -1;

	while ( timeNow.intTime < endTime.intTime )
	{
		const bool cbWrite = timeNow.intTime >= startTime.intTime;

		if ( cbWrite )
		{
			CEMSTime oHourCheck = timeNow;
			EMSTIMEFIELDS tmHourCheck;
			oHourCheck.GetTime( &tmHourCheck );
			if ( tmHourCheck.nHour != nCurrentHour )
			{
				nCurrentHour = tmHourCheck.nHour;
				for ( size_t n = 0; n < vRuns.size(); n++ )
					vRuns[n]->pWriter->EnsureHourFileOpen( nCurrentHour, vRuns[n]->pCombiner->szIpAddress );
			}
		}

		// 1. Primary constellation for every run. Without arbitration the secondary
		//    fallback is decided here, as it always was: only when the primary has
		//    nothing schedulable at all.
		for ( size_t n = 0; n < vRuns.size(); n++ )
		{
			CombinerRun& run = *vRuns[n];

			ULONG ulRaw = _ComputeInView( *run.pPA, *run.pPlate, timeNow, vScratch );
			run.SetInView( vScratch, ulRaw, false );

			if ( !cbArbitrate && run.HasSecondary() && !_HasSchedulable( run.vInView, *run.pPlateCfg ) )
			{
				ulRaw = _ComputeInView( *run.pPASecondary, *run.pPlate, timeNow, vScratch );
				if ( _HasSchedulable( vScratch, *run.pPlateCfg ) )
					run.SetInView( vScratch, ulRaw, true );
			}
		}

		// 2. Hand the satellites out.
		std::map<ULONG, size_t> mapOwner;
		_Arbitrate( vRuns, vAllRuns, cbArbitrate, cdMargin, culCap, mapPrevOwner, mapOwner );

		// 3. With arbitration, a run left with nothing from its primary tries its
		//    secondary, competing only for what nobody owns yet.
		if ( cbArbitrate )
		{
			std::vector<size_t> vRetry;
			for ( size_t n = 0; n < vRuns.size(); n++ )
			{
				CombinerRun& run = *vRuns[n];
				if ( run.ulOwned != 0 || !run.HasSecondary() )
					continue;

				ULONG ulRaw = _ComputeInView( *run.pPASecondary, *run.pPlate, timeNow, vScratch );
				if ( _HasSchedulable( vScratch, *run.pPlateCfg ) )
				{
					run.SetInView( vScratch, ulRaw, true );
					vRetry.push_back( n );
				}
			}

			if ( !vRetry.empty() )
				_Arbitrate( vRuns, vRetry, true, cdMargin, culCap, mapPrevOwner, mapOwner );
		}

		// 4. Trace what changed: satellites moving between plates, and satellites
		//    every run that could take them was too full to. Transitions only, so
		//    an overloaded hour costs a line per satellite, not one per second.
		if ( cbWrite )
		{
			std::set<ULONG> setUnscheduled;
			std::string szLog;
			char szTime[32] = "";
			char szLine[256];

			_FormatTime( timeNow, szTime, sizeof(szTime) );

			if ( cbArbitrate )
			{
				for ( size_t n = 0; n < vRuns.size(); n++ )
				{
					const CombinerRun& run = *vRuns[n];
					for ( size_t i = 0; i < run.vInView.size(); i++ )
					{
						const ULONG ulSatID = run.vInView[i].ulSatID;
						if ( _IsArbitrated( ulSatID ) && !mapOwner.count( ulSatID )
							&& _IsSchedulable( run.vInView[i], *run.pPlateCfg ) )
						{
							setUnscheduled.insert( ulSatID );
						}
					}
				}

				for ( std::map<ULONG, size_t>::const_iterator it = mapOwner.begin(); it != mapOwner.end(); ++it )
				{
					std::map<ULONG, size_t>::const_iterator prev = mapPrevOwner.find( it->first );
					if ( prev == mapPrevOwner.end() || prev->second == it->second )
						continue;

					const CombinerRun& from = *vRuns[ prev->second ];
					const CombinerRun& to   = *vRuns[ it->second ];
					_snprintf_s( szLine, sizeof(szLine), _TRUNCATE,
						"%s Handover SatID %lu: plate %u combiner %u -> plate %u combiner %u\n",
						szTime, it->first, from.PlateId(), from.CombinerId(), to.PlateId(), to.CombinerId() );
					szLog += szLine;
				}

				for ( std::set<ULONG>::const_iterator it = setUnscheduled.begin(); it != setUnscheduled.end(); ++it )
				{
					if ( setPrevUnscheduled.count( *it ) )
						continue;
					_snprintf_s( szLine, sizeof(szLine), _TRUNCATE,
						"%s SatID %lu not scheduled: every combiner that can see it already has "
						"MaxSatellites=%lu\n", szTime, *it, culCap );
					szLog += szLine;
				}
			}
			else
			{
				for ( size_t n = 0; n < vRuns.size(); n++ )
				{
					const CombinerRun& run = *vRuns[n];
					ULONG ulSchedulable = 0;
					for ( size_t i = 0; i < run.vInView.size(); i++ )
						if ( _IsSchedulable( run.vInView[i], *run.pPlateCfg ) ) ulSchedulable++;

					if ( ulSchedulable > culCap )
					{
						_snprintf_s( szLine, sizeof(szLine), _TRUNCATE,
							"Scheduling %lu of %lu schedulable satellites on plate %u combiner %u "
							"(MaxSatellites=%lu); dropping the %lu lowest by plate elevation.\n",
							culCap, ulSchedulable, run.PlateId(), run.CombinerId(), culCap,
							ulSchedulable - culCap );
						szLog += szLine;
					}
				}
			}

			if ( !szLog.empty() )
			{
				FILE* lpTrace = cfg.OpenTraceLog();
				if ( lpTrace )
				{
					fputs( szLog.c_str(), lpTrace );
					fclose( lpTrace );
				}
			}

			setPrevUnscheduled.swap( setUnscheduled );
		}

		// 5. Write. Owned records first, in descending plate elevation (the
		//    collector's nulling keeps the first of two close directions, and its
		//    beam slots fill in file order), then the null-only ones.
		if ( cbWrite )
		{
			bool bTestSun = true;

			for ( size_t n = 0; n < vRuns.size(); n++ )
			{
				CombinerRun& run = *vRuns[n];
				EMSDBFPASSRECORD2 PassRecord;

				for ( size_t i = 0; i < run.vInView.size(); i++ )
				{
					if ( !run.vOwned[i] )
						continue;

					const EMSDBFAZEL& azel = run.vInView[i];
					_FillCommonRecord( run, azel, timeNow, m_ulLutId, PassRecord );

					// Frequency-domain method only for a LEO satellite alone in view.
					PassRecord.wProcessID = ( azel.ulSatID < 300 && run.ulInViewRaw == 1 ) ? 1 : 2;

					_ApplyRefBeacon( run, m_oDMgr, timeNow, PassRecord );

					run.pWriter->WritePassSchedule( PassRecord, run.pCombiner->szIpAddress, bTestSun, run.ActiveConstellation() );
				}

				if ( !cbNullOnly )
					continue;

				// Directions only. Satellites outside this plate's azimuth window never
				// reach vInView, so are not nulled here; the ones that matter most --
				// owned by a neighbour but inside this plate's overlap -- are.
				ULONG ulNullDirections = run.ulOwned;
				for ( size_t i = 0; i < run.vInView.size() && ulNullDirections < cs_ulMaxNullDirections; i++ )
				{
					const EMSDBFAZEL& azel = run.vInView[i];
					if ( run.vOwned[i] || !_IsArbitrated( azel.ulSatID ) )
						continue;

					_FillCommonRecord( run, azel, timeNow, m_ulLutId, PassRecord );
					PassRecord.wProcessID = DBF_PASSREC_NULL_ONLY;
					CEMSDBFDataMgr::ClearRefBeacon( &PassRecord );

					run.pWriter->WritePassSchedule( PassRecord, run.pCombiner->szIpAddress, bTestSun, run.ActiveConstellation() );
					ulNullDirections++;
				}
			}
		}

		mapPrevOwner.swap( mapOwner );

		timeNow.intTime += c_iNanoSecsPerSec;
	}

	for ( size_t n = 0; n < vRuns.size(); n++ )
		vRuns[n]->pWriter->Reset();	// close the last hour's files

	FILE* lpTrace = cfg.OpenTraceLog();
	if ( lpTrace )
	{
		char szEnd[32] = "";
		_FormatTime( endTime, szEnd, sizeof(szEnd) );
		fprintf( lpTrace, "Pass schedule generation finished (through %s)\n", szEnd );
		fclose( lpTrace );
	}
}


EMS_RESULT 
CEMSDBFSchedulerService::_ServiceProcessLoop( void )
{
	EMS_RESULT hr = EMS_OK;

	try
	{
		BOOL bStopped = FALSE;

		HANDLE hEvent[2];
		hEvent[ 0 ] = m_hEventStop;
		hEvent[ 1 ] = m_hEventSignal;

		while ( !bStopped )
		{
			DWORD dwResult = WaitForMultipleObjects( 2, hEvent, FALSE, c_ulTimeoutInterval );

			switch ( dwResult )
			{
				case WAIT_OBJECT_0:		// asked to stop 
					{
						bStopped = TRUE;
					}
					break;

				case WAIT_OBJECT_0 + 1:	// signalled!
					break;

				default:
				case WAIT_TIMEOUT:
					{
						if( _OkayToStop() != m_bStopEnabled )
						{
							// this will recheck and reset SERVICE_ACCEPT_STOP
							ReportServiceStatus( EMS_SERVICE_RUNNING );
						}
						_DoIdle();
					}
					break;
			}
		}
	}
	catch( CEMSException& e )
	{
		CEMSLogHelper::LogException( e );
		hr = e.GetErrCode();
	}
	catch( ... )
	{
		hr = EMS_UNKNOWN_ERROR;
	}

	return hr;
}

BOOL 
CEMSDBFSchedulerService::StopIsAccepted( void )
{
	m_bStopEnabled = _OkayToStop();
	//return m_bStopEnabled;
	return TRUE;
}

BOOL 
CEMSDBFSchedulerService::_OkayToStop( void )
{
	return ( CApiObjBase::ObjectCount() == 0 );
}

EMS_RESULT
CEMSDBFSchedulerService::StartEMSService( DWORD dwArgc, LPTSTR *lpszArgv )
{
	xercesc::XMLPlatformUtils::Initialize();

	EMS_RESULT hr = EMS_OK;
	int nMaxRetries = c_ulShutdownWait / c_ulSleepInterval, nRetries = 0;

	m_dwThreadID = GetCurrentThreadId();

	CEMSSecurityDescriptor secDesc;

	ReportServiceStatus( EMS_SERVICE_RUNNING );

	m_ulMinObjCount = CApiObjBase::ObjectCount();

	secDesc.InitializeFromThreadToken();

	hr = _Init();

	//if( SUCCEEDED(hr) )
	//{
	//	CEMSLogHelper::LogMsg( EMSLogMsgInfo, EMS_TS_STARTED );
	//}
	//else
	//{
	//	CEMSLogMsgParam oParam;
	//	oParam.AddX( hr );

	//	CEMSLogHelper::LogMsg( EMSLogMsgAlarm, EMS_TS_START_FAILED, oParam );
	//}


	if(hr == EMS_OK)
	{
		hr = _ServiceProcessLoop();

		if( FAILED(hr) )
		{
			// Log a warning.
		}

		_ReleaseObjects();

		//CEMSLogHelper::LogMsg( EMSLogMsgInfo, EMS_TS_STOPPED );	
	}

	while ( CApiObjBase::ObjectCount() && ( nRetries++ < nMaxRetries ) )
	{
		Sleep( c_ulSleepInterval );
	}

	xercesc::XMLPlatformUtils::Terminate();

	return hr;
}

EMS_RESULT
CEMSDBFSchedulerService::_Init()
{
	EMS_RESULT hr = EMS_OK;

	try
	{
		CDBFPSConfig::Instance().Load();

		std::string szConfigFile = CDBFPSConfig::Instance().PassScheduleFile();

		hr = m_oDBFPassSchedCfg.ReadDBFConfigFromXML(szConfigFile);

		{
			FILE* lpT = CDBFPSConfig::Instance().OpenTraceLog();
			if ( lpT )
			{
				fprintf( lpT, "=== %s starting ===\n", DBF_PASS_SCHEDULER_BUILD_STRING );
				fprintf( lpT, "_Init: PassScheduleFile=%s  ReadDBFConfigFromXML hr=0x%08X\n",
					szConfigFile.c_str(), hr );
				fclose( lpT );
			}
		}

		hr = m_oDMgr.ReadRefBeacons();

		if(hr == EMS_OK)
		{
			EMSDBFPASSSCHEDULECFG oPassCfg = m_oDBFPassSchedCfg.GetDbfPassScheduleCfg();

			m_ulLutId = oPassCfg.ulLutId;
			m_ulPlates = oPassCfg.vectDbfPlate.size();


			m_vectPlates.clear();
			m_vectPlateLoaded.clear();

			for(ULONG i = 0; i < m_ulPlates; i++)
			{
				// ReadDBFPlateConfigFromXML appends to GetDBFPlatesCfg() only when the
				// file loads, so its index does not follow the config's. Keep
				// m_vectPlates aligned with vectDbfPlate by taking whatever it appended,
				// or a zeroed placeholder flagged as not loaded.
				const size_t nBefore = m_oDBFPassSchedCfg.GetDBFPlatesCfg().size();
				m_oDBFPassSchedCfg.ReadDBFPlateConfigFromXML(oPassCfg.vectDbfPlate[i].szPlateCfgFile);

				EMSDBFARRAY plate;
				memset( &plate, 0, sizeof(EMSDBFARRAY) );
				const bool bLoaded = m_oDBFPassSchedCfg.GetDBFPlatesCfg().size() > nBefore;
				if ( bLoaded )
					plate = m_oDBFPassSchedCfg.GetDBFPlatesCfg().back();

				m_vectPlates.push_back( plate );
				m_vectPlateLoaded.push_back( bLoaded );

				if ( !bLoaded ) continue;

				m_oDMgr.Initialize( oPassCfg.vectDbfPlate[i].vectDbfCombiner, plate.wCellNumber );
			}

			m_vectLeoSats.clear();
			m_vectGalileoSats.clear();
			m_vectBeidouSats.clear();
			m_vectGlonassSats.clear();

			int nLeoSatCount = oPassCfg.vectLeoSats.size();
			int nGaliLeoCount = oPassCfg.vectGalileoSats.size();
			int nBeidouSatCount = oPassCfg.vectBeidouSats.size();
			int nGlonassSatCount = oPassCfg.vectGlonassSats.size();

			for(int i =0; i < nLeoSatCount; i++)
			{
				EMSDBFPASATCFG satCfg;
				satCfg.szType = oPassCfg.vectLeoSats[i].szType;
				satCfg.fFrequency = oPassCfg.vectLeoSats[i].fFrequency;
				satCfg.szPolarisation = oPassCfg.vectLeoSats[i].szPolarisation;
				satCfg.ulSatId = oPassCfg.vectLeoSats[i].ulSatId;
				satCfg.ulPriority = oPassCfg.vectLeoSats[i].ulPriority;

				//memcpy(&satCfg, &oPassCfg.vectLeoSats[i], sizeof(EMSDBFPASATCFG));
				m_vectLeoSats.push_back(satCfg);
			}

			for(int j = 0; j < nGaliLeoCount; j++)
			{
				EMSDBFPASATCFG satCfg;
				//memcpy(&satCfg, &oPassCfg.vectGalileoSats[j], sizeof(EMSDBFPASATCFG));
				satCfg.szType = oPassCfg.vectGalileoSats[j].szType;
				satCfg.fFrequency = oPassCfg.vectGalileoSats[j].fFrequency;
				satCfg.szPolarisation = oPassCfg.vectGalileoSats[j].szPolarisation;
				satCfg.ulSatId = oPassCfg.vectGalileoSats[j].ulSatId;
				satCfg.ulPriority = oPassCfg.vectGalileoSats[j].ulPriority;
				m_vectGalileoSats.push_back(satCfg);
			}

			for(int k = 0; k < nBeidouSatCount; k++)
			{
				EMSDBFPASATCFG satCfg;
				//memcpy(&satCfg, &oPassCfg.vectBeidouSats[k], sizeof(EMSDBFPASATCFG));
				satCfg.szType = oPassCfg.vectBeidouSats[k].szType;
				satCfg.fFrequency = oPassCfg.vectBeidouSats[k].fFrequency;
				satCfg.szPolarisation = oPassCfg.vectBeidouSats[k].szPolarisation;
				satCfg.ulSatId = oPassCfg.vectBeidouSats[k].ulSatId;
				satCfg.ulPriority = oPassCfg.vectBeidouSats[k].ulPriority;
				m_vectBeidouSats.push_back(satCfg);
			}

			for(int m = 0; m < nGlonassSatCount; m++)
			{
				EMSDBFPASATCFG satCfg;
				satCfg.szType = oPassCfg.vectGlonassSats[m].szType;
				satCfg.fFrequency = oPassCfg.vectGlonassSats[m].fFrequency;
				satCfg.szPolarisation = oPassCfg.vectGlonassSats[m].szPolarisation;
				satCfg.ulSatId = oPassCfg.vectGlonassSats[m].ulSatId;
				satCfg.ulPriority = oPassCfg.vectGlonassSats[m].ulPriority;
				m_vectGlonassSats.push_back(satCfg);
			}
		}
	}
	catch(const xml_schema::exception& e)
	{
		//std::cout<<"Exception is "<<e<<std::endl;
		hr = EMS_FALSE;
	}
	catch(...)
	{
		hr = EMS_FALSE;
		//throw;

	}

	return hr;
}

int main(int argc, char* argv[])
{
	printf( "%s\n", DBF_PASS_SCHEDULER_BUILD_STRING );
	if( argc > 1 && ( 0 == _stricmp( argv[1], "-version" ) || 0 == _stricmp( argv[1], "--version" ) ) )
		return 0;

	try
	{
		CEMSDBFSchedulerService oDBFPassSchedService;

		if( argc > 1 &&
			0 == stricmp( argv[1], "-debug" ) )
		{
			oDBFPassSchedService.RunAsService( FALSE );	// for DEBUGGING
		}

		oDBFPassSchedService.AllowPause( FALSE );
		oDBFPassSchedService.Run( oDBFPassSchedService.GetService(), argc, argv );
	}
	catch( CEMSException& e )
	{
		CEMSLogHelper::LogException( e );
	}
	catch( ... )
	{
		CEMSLogHelper::LogMsg( EMSLogMsgAlarm, EMS_EXCEPTION );
	}

	return 0;
}


EMS_RESULT 
CEMSDBFSchedulerService::StopEMSService( void ) 
{
	ReportServiceStatus( EMS_SERVICE_STOP_PENDING );

	SetEvent( m_hEventStop );

	return EMS_OK; 
}

EMS_RESULT 
CEMSDBFSchedulerService::PauseEMSService( void )
{
	if ( !m_bPaused )
	{
		m_bPaused = TRUE;

		SetEvent( m_hEventSignal );
	}
	return EMS_OK; 
}

EMS_RESULT 
CEMSDBFSchedulerService::ContinueEMSService( void )
{
	if ( m_bPaused )
	{
		m_bPaused = FALSE;

		SetEvent( m_hEventSignal );
	}
	return EMS_OK;
}