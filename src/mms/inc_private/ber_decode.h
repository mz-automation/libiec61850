/*
 *  ber_decode.h
 *
 *  Copyright 2013-2026 Michael Zillgith
 *
 *  This file is part of libIEC61850.
 *
 *  libIEC61850 is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  libIEC61850 is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with libIEC61850.  If not, see <http://www.gnu.org/licenses/>.
 *
 *  See COPYING file for the complete license text.
 */

#ifndef BER_DECODER_H_
#define BER_DECODER_H_

#include "libiec61850_platform_includes.h"

/**
 * \brief Decode the length field of a BER encoded element.
 *
 * The length is stored in the variable pointed to by length.
 * The function returns the new buffer position after decoding the length field,
 * or -1 if an error occurred (e.g., invalid length encoding, length exceeds maxBufPos, etc.).
 *
 * \note This function handles both definite and indefinite length forms, but only accepts a maximum of 3 length bytes for the definite form.
 *
 * \param buffer The buffer containing the BER encoded data.
 * \param length Pointer to an integer where the decoded length will be stored.
 * \param bufPos The current position in the buffer from where to start decoding.
 * \param maxBufPos The maximum valid position in the buffer (i.e., buffer size).
 *
 * \return The new buffer position after decoding the length field, or -1 on error.
 */
LIB61850_INTERNAL int
BerDecoder_decodeLength(uint8_t* buffer, int* length, int bufPos, int maxBufPos);

LIB61850_INTERNAL char*
BerDecoder_decodeString(uint8_t* buffer, int strlen, int bufPos, int maxBufPos);

/**
 * \brief Decode a non-negative BER INTEGER in the uint32 range
 *
 * \return the unsigned integer value or 0 in case of any decoding error
 *
 * \note Caller must validate that the length of the uint32 value does not exceed the buffer size.
 */
LIB61850_INTERNAL uint32_t
BerDecoder_decodeUint32(uint8_t* buffer, int intlen, int bufPos);

/**
 * \note Caller must validate that the length of the uint32 value does not exceed the buffer size.
 */
LIB61850_INTERNAL int32_t
BerDecoder_decodeInt32(uint8_t* buffer, int intlen, int bufPos);

/**
 * \note Caller must validate that the length of the float value is correct (5 bytes)
 */
LIB61850_INTERNAL float
BerDecoder_decodeFloat(uint8_t* buffer, int bufPos);

/**
 * \note Caller must validate that the length of the double value is correct (9 bytes)
 */
LIB61850_INTERNAL double
BerDecoder_decodeDouble(uint8_t* buffer, int bufPos);

LIB61850_INTERNAL bool
BerDecoder_decodeBoolean(uint8_t* buffer, int length, int bufPos);

LIB61850_INTERNAL void
BerDecoder_decodeOID(uint8_t* buffer, int bufPos, int length, ItuObjectIdentifier* oid);

#endif /* BER_DECODER_H_ */
