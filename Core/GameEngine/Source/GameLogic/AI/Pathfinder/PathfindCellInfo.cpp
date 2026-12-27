/*
**	Command & Conquer Generals Zero Hour(tm)
**	Copyright 2025 Electronic Arts Inc.
**
**	This program is free software: you can redistribute it and/or modify
**	it under the terms of the GNU General Public License as published by
**	the Free Software Foundation, either version 3 of the License, or
**	(at your option) any later version.
**
**	This program is distributed in the hope that it will be useful,
**	but WITHOUT ANY WARRANTY; without even the implied warranty of
**	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
**	GNU General Public License for more details.
**
**	You should have received a copy of the GNU General Public License
**	along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

#include "PreRTS.h"
#include "GameLogic/Pathfinder/PathfindCellInfo.h"

constexpr const UnsignedInt CELL_INFOS_TO_ALLOCATE = 30000;

PathfindCellInfo *PathfindCellInfo::s_infoArray = nullptr;
PathfindCellInfo *PathfindCellInfo::s_firstFree = nullptr;

#if RETAIL_COMPATIBLE_PATHFINDING
void PathfindCellInfo::forceCleanPathFindCellInfos()
{
	PathfindOpenListIndex::invalidate();
	for (Int i = 0; i < CELL_INFOS_TO_ALLOCATE - 1; i++) {
		s_infoArray[i].m_nextOpen = nullptr;
		s_infoArray[i].m_prevOpen = nullptr;
		s_infoArray[i].m_open = FALSE;
		s_infoArray[i].m_closed = FALSE;
	}
}
#endif

/**
 * Allocates a pool of pathfind cell infos.
 */
void PathfindCellInfo::allocateCellInfos()
{
	releaseCellInfos();
	s_infoArray = MSGNEW("PathfindCellInfo") PathfindCellInfo[CELL_INFOS_TO_ALLOCATE];	// pool[]ify
#if RETAIL_COMPATIBLE_PATHFINDING
	PathfindOpenListIndex::invalidate();
	for (Int k=0; k<CELL_INFOS_TO_ALLOCATE; k++) {
		s_infoArray[k].m_openListStamp = 0;
		s_infoArray[k].m_openListCost = 0;
	}
#endif
	s_infoArray[CELL_INFOS_TO_ALLOCATE-1].m_pathParent = nullptr;
	s_infoArray[CELL_INFOS_TO_ALLOCATE-1].m_isFree = true;
	s_firstFree = s_infoArray;
	for (Int i=0; i<CELL_INFOS_TO_ALLOCATE-1; i++) {
		s_infoArray[i].m_pathParent = &s_infoArray[i+1];
		s_infoArray[i].m_isFree = true;
	}
}

/**
 * Releases a pool of pathfind cell infos.
 */
void PathfindCellInfo::releaseCellInfos()
{
	if (s_infoArray==nullptr) {
		return; // haven't allocated any yet.
	}
	Int count=0;
	while (s_firstFree) {
		count++;
		DEBUG_ASSERTCRASH(s_firstFree->m_isFree, ("Should be freed."));
		s_firstFree = s_firstFree->m_pathParent;
	}
	DEBUG_ASSERTCRASH(count==CELL_INFOS_TO_ALLOCATE, ("Error - Allocated cellinfos."));
	delete[] s_infoArray;
	s_infoArray = nullptr;
	s_firstFree = nullptr;
}

/**
 * Gets a pathfindcellinfo.
 */
PathfindCellInfo *PathfindCellInfo::getACellInfo(PathfindCell *cell,const ICoord2D &pos)
{
	PathfindCellInfo *info = s_firstFree;
	if (s_firstFree) {
		DEBUG_ASSERTCRASH(s_firstFree->m_isFree, ("Should be freed."));
		s_firstFree = s_firstFree->m_pathParent;
		info->m_isFree = false;  // Just allocated it.
		info->m_cell = cell;
		info->m_pos = pos;

		info->m_nextOpen = nullptr;
		info->m_prevOpen = nullptr;
		info->m_pathParent = nullptr;
		info->m_costSoFar = 0;
		info->m_totalCost = 0;
		info->m_open = 0;
		info->m_closed = 0;
		info->m_obstacleID = INVALID_ID;
		info->m_goalUnitID = INVALID_ID;
		info->m_posUnitID = INVALID_ID;
		info->m_goalAircraftID = INVALID_ID;
		info->m_obstacleIsFence = false;
		info->m_obstacleIsTransparent = false;
		info->m_blockedByAlly = false;
	}
	return info;
}

/**
 * Returns a pathfindcellinfo.
 */
void PathfindCellInfo::releaseACellInfo(PathfindCellInfo *theInfo)
{
	DEBUG_ASSERTCRASH(!theInfo->m_isFree, ("Shouldn't be free."));
	//@ todo -fix this assert on usa04.  jba.
	//DEBUG_ASSERTCRASH(theInfo->m_obstacleID==0, ("Shouldn't be obstacle."));
#if RETAIL_COMPATIBLE_PATHFINDING
	PathfindOpenListIndex::forget(theInfo);
#endif
	theInfo->m_pathParent = s_firstFree;
	s_firstFree = theInfo;
	s_firstFree->m_isFree = true;
}

#if RETAIL_COMPATIBLE_PATHFINDING
//----------------------- PathfindOpenListIndex ---------------------------------------

// The total cost is an UnsignedShort. One bit per cost says whether an entry of that cost is on the list, and
// two summary levels on top find the next lower used cost in a few steps.
static constexpr const UnsignedInt COST_COUNT = 65536;
static PathfindCellInfo *s_lastOfCost[COST_COUNT];	// only meaningful where the bit is set
static UnsignedInt s_costBits[COST_COUNT / 32];
static UnsignedInt s_costBits1[COST_COUNT / 32 / 32];
static UnsignedInt s_costBits2[COST_COUNT / 32 / 32 / 32];

Bool PathfindOpenListIndex::s_valid = false;
UnsignedInt PathfindOpenListIndex::s_stamp = 0;
UnsignedInt PathfindOpenListIndex::s_count = 0;

static inline Int highestBit( UnsignedInt bits )
{
#if defined(__GNUC__) || defined(__clang__)
	return 31 - __builtin_clz(bits);
#else
	Int bit = 0;
	while (bits >>= 1) bit++;
	return bit;
#endif
}

void PathfindOpenListIndex::begin()
{
	for (UnsignedInt k = 0; k < ARRAY_SIZE(s_costBits2); ++k) {
		while (s_costBits2[k]) {
			const UnsignedInt j = k * 32 + highestBit(s_costBits2[k]);
			while (s_costBits1[j]) {
				const UnsignedInt i = j * 32 + highestBit(s_costBits1[j]);
				s_costBits[i] = 0;
				s_costBits1[j] &= ~(1u << (i & 31));
			}
			s_costBits2[k] &= ~(1u << (j & 31));
		}
	}
	if (++s_stamp == 0)
		s_stamp = 1;
	s_count = 0;
	s_valid = true;
}

Bool PathfindOpenListIndex::isTracked( const PathfindCellInfo *info )
{
	return info->m_openListStamp == s_stamp;
}

void PathfindOpenListIndex::add( PathfindCellInfo *info )
{
	const UnsignedInt cost = info->m_totalCost;
	info->m_openListStamp = s_stamp;
	info->m_openListCost = cost;
	s_lastOfCost[cost] = info;
	s_costBits[cost >> 5] |= 1u << (cost & 31);
	s_costBits1[cost >> 10] |= 1u << ((cost >> 5) & 31);
	s_costBits2[cost >> 15] |= 1u << ((cost >> 10) & 31);
	s_count++;
}

void PathfindOpenListIndex::remove( PathfindCellInfo *info )
{
	if (!s_valid)
		return;
	if (info->m_openListStamp != s_stamp) {
		invalidate();
		return;
	}

	const UnsignedInt cost = info->m_openListCost;	// m_totalCost may already hold the cost for the next insertion
	if (s_lastOfCost[cost] == info) {
		PathfindCellInfo *prev = info->m_prevOpen;
		if (prev && prev->m_openListStamp == s_stamp && prev->m_openListCost == cost) {
			s_lastOfCost[cost] = prev;
		} else {
			s_costBits[cost >> 5] &= ~(1u << (cost & 31));
			if (s_costBits[cost >> 5] == 0) {
				s_costBits1[cost >> 10] &= ~(1u << ((cost >> 5) & 31));
				if (s_costBits1[cost >> 10] == 0)
					s_costBits2[cost >> 15] &= ~(1u << ((cost >> 10) & 31));
			}
		}
	}
	info->m_openListStamp = 0;
	s_count--;
}

void PathfindOpenListIndex::forget( PathfindCellInfo *info )
{
	if (info->m_openListStamp == s_stamp)
		invalidate();
	info->m_openListStamp = 0;
}

PathfindCellInfo *PathfindOpenListIndex::findLastNotAbove( UnsignedInt cost )
{
	UnsignedInt word = cost >> 5;
	UnsignedInt bits = s_costBits[word] & (0xFFFFFFFFu >> (31 - (cost & 31)));
	if (!bits) {
		// no entry in this word: find the nearest lower word that has one
		UnsignedInt word1 = word >> 5;
		UnsignedInt bits1 = s_costBits1[word1] & ((1u << (word & 31)) - 1);
		if (!bits1) {
			UnsignedInt word2 = word1 >> 5;
			UnsignedInt bits2 = s_costBits2[word2] & ((1u << (word1 & 31)) - 1);
			while (!bits2) {
				if (word2 == 0)
					return nullptr;
				bits2 = s_costBits2[--word2];
			}
			word1 = word2 * 32 + highestBit(bits2);
			bits1 = s_costBits1[word1];
		}
		word = word1 * 32 + highestBit(bits1);
		bits = s_costBits[word];
	}
	return s_lastOfCost[word * 32 + highestBit(bits)];
}
#endif
