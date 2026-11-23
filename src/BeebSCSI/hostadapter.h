/************************************************************************
	hostadapter.h

	BeebSCSI Acorn host adapter functions
    BeebSCSI - BBC Micro SCSI Drive Emulator
    Copyright (C) 2018 Simon Inns

	This file is part of BeebSCSI.

    BeebSCSI is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.

	Email: simon.inns@gmail.com

************************************************************************/

#ifndef HOSTADAPTER_H_
#define HOSTADAPTER_H_

// Function prototypes (implemented in ../harddisc_emulator.c, which
// stands in for the AVR host adapter)

/* The AVR host adapter's set-up and databus-direction functions have no
   counterpart on the Pi (the VPU drives the bus): named gate, not
   deletion, so future BeebSCSI diffs stay clean. */
#define BEEBSCSI_AVR_HOSTADAPTER 0

#if BEEBSCSI_AVR_HOSTADAPTER
void hostadapterInitialise(void);
void hostadapterReset(void);
#endif

uint8_t hostadapterReadDatabus(void);
#if BEEBSCSI_AVR_HOSTADAPTER
void hostadapterWritedatabus(uint8_t databusValue);

void hostadapterDatabusInput(void);
void hostadapterDatabusOutput(void);
#endif

uint8_t hostadapterReadByte(void);
void hostadapterWriteByte(uint8_t databusValue);

// One block of `length` bytes (the LUN's block size); the plain forms move
// the 256-byte block of the VFS LUNs, the F-codes and the FAT transfer
uint32_t hostadapterPerformReadDMALen(const uint8_t *dataBuffer, uint32_t length);
uint32_t hostadapterPerformWriteDMALen(uint8_t *dataBuffer, uint32_t length);
uint32_t hostadapterPerformReadDMA(const uint8_t *dataBuffer);
uint32_t hostadapterPerformWriteDMA(uint8_t *dataBuffer);

// Around one sector's byte loop: BeebSCSI's cli()/sei() on the Pi
// (cpuspecific.h) - the audio DMA interrupt is held off meanwhile
void hostadapterTransferBegin(void);
void hostadapterTransferEnd(void);

bool hostadapterConnectedToExternalBus(void);

void hostadapterWriteResetFlag(bool flagState);
bool hostadapterReadResetFlag(void);
void hostadapterWriteDataPhaseFlags(bool message, bool commandNotData, bool inputNotOutput);

void hostadapterWriteBusyFlag(bool flagState);
void hostadapterWriteRequestFlag(bool flagState);
bool hostadapterReadSelectFlag(void);

#endif /* HOSTADAPTER_H_ */