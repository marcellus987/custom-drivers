/*
 * sdCard_driver_v2.c
 *
 *  Created on: Nov 17, 2026
 *      Author: Marcellus Von Sacramento
 */

#include "sdCard_driver_v2.h"
#include <string.h>

#define SD_DUMMY_BYTE	(0xFFU)
#define SD_NOT_BUSY		(0xFFU)
#define CMD_TEMPLATE		(0x40U) /* Command template: 0 1 ... 1 */
#define ONE_K			(1000U)
#define TEN_K			(10000U)
#define R1_RETRY_COUNT 	(TEN_K) /* Retry until CRC bit is cleared. */
#define BUSY_SIGNAL_TIMEOUT (TEN_K) /* For CMD12. */
#define READ_WRITE_RETRY_COUNT (TEN_K) /* Retry until start token is received. */

/* The following are SD Card SPI command indices derived from SD Specification Part 1. */
#define CMD0 	(0x00U) /* Resets the SD Memory Card. */
#define CMD8 	(0x08U) /* See SD-card specification document. */
#define CMD9 	(0x09U) /* Asks selected card to send its card-specific data. */
#define CMD12	(0x0CU) /* Command to force card to stop transmission in multiple block operation. */
#define CMD13 	(0x0DU) /* Asks the selected card to send its status register. */
#define CMD16	(0x10U) /* Sets read and write block length in bytes. */
#define CMD17 	(0x11U) /* Reads a single block of the size selected by SET_BLOCKLEN command. */
#define CMD18	(0x12U) /* Continuously transfer data blocks from card to host until interrupted by CMD12. */
#define CMD24 	(0x18U) /* Writes a block of the size selected by the SET_BLOCKLEN command. */
#define CMD25	(0x19U) /* Continuously writes a block data until 'Stop Tran' token is sent (instead of Start Block). */
#define CMD55 	(0x37U) /* Defines to the card that the next command is an application specific command rather than a standard command. */
#define CMD58 	(0x3AU) /* Reads the OCR register of a card. CCS bit is assigned to OCR[30]. */
#define ACMD41 	(0x29U) /* Sends host capacity support information and activates card's initialization process. */

/* Start Block Tokens and 'Stop Tran' Token.*/
#define SINGLE_BLOCK_WRITE_START_TOKEN  	(0xFEU)  /* Send to card for single block write. */
#define SINGLE_BLOCK_READ_START_TOKEN   	(0xFEU)  /* Send to card for single block read. */
#define MULTIPLE_BLOCK_READ_START_TOKEN 	(0xFEU)  /* Send to card for multiple block read. CMD12 is used to stop multiple block read.*/
#define MULTIPLE_BLOCK_WRITE_START_TOKEN (0xFCU) /* Send to card for each block in multiple block write. */
#define MULTIPLE_BLOCK_WRITE_STOP_TOKEN  (0xFDU) /* Send to card to stop writing in multiple block write. */

/* Arbitrary loop timeout. */
#define RESPONSE_TIMEOUT (1000U)
#define DATA_TIMEOUT (50000U)

/* Command and Data width in Bytes.*/
#define CMD_TOKEN_BYTE_LEN 	(6U)
#define CMD_ARG_BYTE_LEN		(4U) /* 4-byte command argument. */
#define DATA_TOKEN_WIDTH 	(512U) /* For SDHC and SDXC only. For SDSC, block length is set by CMD16. */

/* Response width in Bytes. */
#define R1_RESPONSE_WIDTH (1U)
#define R2_RESPONSE_WIDTH (2U)
#define R3_RESPONSE_WIDTH (5U)
#define R7_RESPONSE_WIDTH (5U)

/* The following are generator polynomials for generating CRCs.*/
#define CRC7_POLYNOMIAL (0x09U)
#define CRC16_POLYNOMIAL (0x1021U)

/* 48-bit command format. */
typedef struct {
	uint8_t msb;			/* Most Significant Byte = 8-bit: 1-bit Start + 1-bit Direction + 4-bit Command Index. */
	uint8_t arg[4];		/* 32-bit: Argument. */
	uint8_t lsb;			/* Least Significant Byte = 8-bit: 7-bit CRC7 + 1-bit Stop. */
} command_token_t;

typedef enum {
	R1_RESPONSE = 0,
	R2_RESPONSE,
	R3_RESPONSE,
	R7_RESPONSE
} response_type_t;


typedef struct {
	uint8_t startToken;     /* Start of transmission from host to SD, or vice-versa. */
	uint8_t dataBlock[512]; /* The actual data from host to SD, or vice-versa. */
	uint8_t crc16[2];       /* 16-bit CRC. */
} data_token_t;

/* Card response structures. */
typedef uint8_t r1_response_t;

typedef struct {
	r1_response_t r1;
	uint8_t r2;
} r2_response_t;

typedef struct {
	r1_response_t r1;
	uint8_t ocr[4]; /* Operating condition register of the card. */
} r3_response_t;

typedef struct {
	r1_response_t r1;
	uint8_t cic[4]; /* Card interface condition. */
} r7_response_t;

/* CMD12 must be sent in case of the following data errors during multiple block write.
 * CMD13 can be used to retrieve the cause of write problem.
 * CMD22 can be used to find the number of well-written blocks.
 * */
typedef enum {
	WR_DATA_ACCEPTED = 0X05,
	WR_DATA_REJECTED_CRC_ERROR = 0X0B, /* Data rejected due to a CRC error. */
	WR_DATA_REJECTED_WRITE_ERROR = 0X0D /* Data rejected due to a Write error. */
} data_write_response_token_t;

typedef enum {
	RD_CLEAR = 0,
	RD_UNKNOWN_ERROR = 0X01, /* A general or an unknown error occurred during the operation. */
	RD_CC_ERROR = 0X02, /* Internal card controller error. */
	RD_CARD_ECC_FAILED = 0X04, /* Card internal ECC was applied but failed to correct the data.*/
	RD_OUT_OF_RANGE_OR_CSD_OVERWRITE = 0X08, /* Address out of range. */
} data_read_error_token_t;

/* Bit label for responses. */
/* R1 response. */
typedef enum {
	R1_CLEAR = 0x00,
	R1_IN_IDLE = 0x01,
	R1_ERASE_RESET = 0x02,
	R1_ILLEGAL_COMMAND = 0x04,
	R1_COM_CRC_ERROR = 0x08,
	R1_ERASE_SEQUENCE_ERROR = 0x10,
	R1_ADDRESS_ERROR = 0x20,
	R1_PARAMETER_ERROR = 0x30,
	R1_FATAL_ERROR = 0x7F
} r1_bit_label_t;

typedef enum {
	R2_CLEAR = 0X00,
	R2_CARD_LOCKED = 0X01, /* Set when the card is locked by the user. Reset when it is unlocked. */
	R2_WP_ERASE_SKIP_OR_LOCK_UNLOCK_CMD_FAILED = 0X02, /* It is set when the host attempts to erase a write-protected
										                 sector or makes a sequence or password errors during card lock/unlock operation.*/
	R2_UNKNOWN_ERROR = 0X04, /* A general or an unknown error occurred during the operation. */
	R2_CC_ERROR = 0X08, /* Internal card controller error. */
	R2_CARD_ECC_FAILED = 0X10, /* Card internal ECC was applied but failed to correct the data.*/
	R2_WP_VIOLATION = 0X20, /*The command tried to write a write-protected block. */
	R2_ERASE_PARAM = 0X40, /* An invalid selection for erase, sectors or groups. */
	R2_OUT_OF_RANGE_OR_CSD_OVERWRITE = 0X80, /* Address out of range. */
	R2_FATAL_ERROR = 0X7F
} r2_bit_label_t;

typedef enum {
	/* General command result. */
	CMD_ACCEPTED = 0,
	ILLEGAL_CMD,
	CRC_ERROR,
	ADDRESS_ERROR,
	PARAMETER_ERROR,
	FATAL_ERROR
} CMDRESULT;

/* Globals START. */
uint8_t isLittleEndian;
/* Globals END. */

/***** Helper method declaration START. *****/
static void selectDev(const sdCard_instance_t *dev);
static void deselectDev(const sdCard_instance_t *dev);
static uint8_t generateCRC7(const uint8_t* input, uint8_t size);
static uint16_t generateCRC16(const uint8_t* input, uint32_t size);
//static void print_cmdtoken(uint8_t* cmd_token);
//static void print_response(uint8_t* response, uint8_t size);
static void buildCommand(command_token_t *cmdToken, uint8_t cmd, uint8_t *arg, uint8_t needCRC);
static CMDRESULT sendCmd(const sdCard_instance_t *dev, command_token_t *cmdTok, uint8_t *r1, uint8_t *rem, uint8_t resLen);
static uint8_t cardIsBusy(const sdCard_instance_t *dev);
static uint8_t checkReadCrc(uint8_t *data, uint8_t *expectedCrc);
static uint8_t buildDataCrc(const uint8_t *data, uint32_t dataLen, uint8_t *dest, uint8_t destLen);
/***** Helper method declaration END. *****/

/***** Helper functions definition START. *****/
static void selectDev(const sdCard_instance_t *dev) {
	dev->pinWrite(dev->csPin.port, dev->csPin.pin, 0);
}

static void deselectDev(const sdCard_instance_t *dev) {
	dev->pinWrite(dev->csPin.port, dev->csPin.pin, 1);
}

static uint8_t generateCRC7(const uint8_t* input, uint8_t size) {
	uint8_t crc = 0;

	for(int i = 0; i < size; ++i) {
		uint8_t currentByte = input[i];

		for(int j = 0; j < 8; ++j) {
			uint8_t crc_msb = (crc & 0x40) ? 1 : 0;
			uint8_t bit = (currentByte & 0x80) ? 1 : 0;

			crc <<= 1;

			if(crc_msb ^ bit) {
				crc ^= CRC7_POLYNOMIAL;
			}
			currentByte <<= 1;   // <-- move this to the end
		}
	}

	/* Only need 7-bits. */
	return (crc & 0x7F);
} /* generateCRC7() END. */

static uint16_t generateCRC16(const uint8_t* input, uint32_t size) {
	uint16_t crc = 0;
	uint32_t crc_msb_pos = 15;

	for(int i = 0; i < size; ++i) {
		uint8_t currentByte = input[i];

		for(int j = 7; j >= 0; --j) {
			/* Extract one data bit. */
			uint8_t crc_msb = (crc >> crc_msb_pos) & 1;
			uint8_t bit = (currentByte >> j) & 1;

			/* Make space for new bit. */
			crc <<= 1;

			/* Check if CRC MSB is 1. */
			if(crc_msb ^ bit) {
				// XOR.
				crc ^= CRC16_POLYNOMIAL;
			}
		}
	}

	return crc;
} /* generateCRC16() END. */

static void buildCommand(command_token_t *cmdToken, uint8_t cmd, uint8_t *arg, uint8_t needCRC) {
	cmdToken->msb = CMD_TEMPLATE | cmd;

	if(arg != NULL) {
		memcpy(cmdToken->arg, arg, CMD_ARG_BYTE_LEN);
	}
	else {
		memset(cmdToken->arg, 0, CMD_ARG_BYTE_LEN); /* Stuff or reserved bytes set to 0. */
	}

	/* Some command do not need CRC and stop bit such as ACMD41 in SPI mode. */
	if(needCRC) {
		cmdToken->lsb = ((generateCRC7((uint8_t*)cmdToken, CMD_TOKEN_BYTE_LEN - 1) << 1) | 0x01);
	}
	else {
		cmdToken->lsb = 0x01;
	}
} /* buildCommand() END. */

/* Sends command from host to card. */
static CMDRESULT sendCmd(const sdCard_instance_t *dev, command_token_t *cmdTok, uint8_t *r1, uint8_t *rem, uint8_t resLen) {
	if((dev == NULL) || (r1 == NULL) || (resLen < 1) || (rem == NULL && resLen > 1)) {
		return PARAMETER_ERROR;
	}

	uint8_t dummyByte[resLen];

	if(resLen > 1) {
		memset(dummyByte, SD_DUMMY_BYTE, resLen);
	}
	else {
		dummyByte[0] = SD_DUMMY_BYTE;
	}

	/* Send command. */
	dev->spiTransmit(dev->spiHandle, (uint8_t*)cmdTok, CMD_TOKEN_BYTE_LEN);

	/* Attempt to get response from card. */
	for(int i = 0; i < R1_RETRY_COUNT; ++i) {
		/* Get R1 response. */
		dev->spiTransmitReceive(dev->spiHandle, dummyByte, r1, R1_RESPONSE_WIDTH);

		/* Wait until valid R1 response and CRC flag bit clears. */
		if(((*r1 & 0x80) == 0) && ((*r1 & R1_COM_CRC_ERROR) == 0)) {
			/* Then, check if command is valid. */
			if(*r1 & R1_ILLEGAL_COMMAND) { /* Invalid command. */
				return ILLEGAL_CMD;
			}

			/* If valid, check if more response is expected from card. */
			if(resLen > 1) {
				/* Get rest of response. */
				dev->spiTransmitReceive(dev->spiHandle, dummyByte, rem, resLen - 1); /* -1 for R1. */
			}

			return CMD_ACCEPTED;	 /* Depending on the command this might a be sufficient return value.
								  * Otherwise, validation of other R1 bits, aside from CRC and illegal
								  *	command flag bits which are checked here already, must be performed.
								  * */
		}
	}

	return CRC_ERROR; /* CRC flag never cleared even after multiple retries. */
} /* sendCmd() END. */

static uint8_t checkReadCrc(uint8_t *data, uint8_t *expectedCrc) {
	uint16_t genCrc = generateCRC16(data, DATA_TOKEN_WIDTH);

	if(isLittleEndian) { /* Since CRC from card is MSB first. */
		uint16_t temp = genCrc;
		genCrc = ((temp & 0x00FFU) << 8) | ((temp &0xFF00U) >> 8);
	}

	return(memcmp(&genCrc, expectedCrc, sizeof(genCrc)));
} /* checkReadCrc() END. */

static uint8_t buildDataCrc(const uint8_t *data, uint32_t dataLen, uint8_t *dest, uint8_t destLen) {
	if((data == NULL) || (dest == NULL) ||
	   (dataLen < DATA_TOKEN_WIDTH) || (destLen < 2)) {
		return 1;
	}

	uint16_t crc = generateCRC16(data, dataLen);
	if(isLittleEndian) {
		uint16_t temp = crc;
		crc = ((temp & 0x00FFU) << 8) | ((temp &0xFF00U) >> 8);
	}

	memcpy(dest, &crc, 2);
	return 0;
} /* buildDataCrc() END. */

static uint8_t cardIsBusy(const sdCard_instance_t *dev) {
	uint8_t busyStatus = 0;
	uint8_t dummyByte = SD_DUMMY_BYTE;
	/* Poll card for not busy status. Card pulls down MISO line while busy. */
	for(int i = 0; i < BUSY_SIGNAL_TIMEOUT; ++i) {
		dev->spiTransmitReceive(dev->spiHandle, &dummyByte, &busyStatus, 1);
		if(busyStatus == SD_NOT_BUSY) {
			break;
		}
	}
	return (busyStatus != SD_NOT_BUSY);
} /* cardIsBusy() END. */

/***** Helper functions definition END. *****/


uint8_t xSd_Init_v2(sdCard_instance_t *dev) {
	if(dev->initialized) {
		return 0;
	}

	if(dev->spiHandle == NULL) {
		return 1;
	}

	/* Check SPI communication state. */
//	if(!(dev->getState(dev->spiHandle))) {
//		return 1; /* Failure. SPI not initialized or ready for use. */
//	}

	/* Check endianness of system. This is for addressing purposes. */
	uint16_t temp = 0x4321U;
	isLittleEndian = *((uint8_t*)&temp) == 0x21U; /* LSB is at lowest address. */

	/* Baud rate for initialization: <= 400KHz. */
	dev->setBaudrate(dev->spiHandle, 1);

	/* SD Power Up Sequence START. */
	/* Per datasheet: 0.1ms to 35ms max ramp up time (time it takes for VDD to be stable)
	 * plus the the 1ms required VDD stable time.*/
	/* 40ms just to be conservative and safe. */
	dev->delay(40);

	deselectDev(dev);
	/* Send at least 74-clock (>=74 bits) cycle worth of dummy bytes to ensure power is stable before sending first command. */
	uint8_t dum[20];
	memset(dum, SD_DUMMY_BYTE, 20);
	dev->spiTransmit(dev->spiHandle, dum, sizeof(dum));
	/* SD Power Up Sequence END. */

	/* Start initialization. */
	command_token_t cmdTok;
	CMDRESULT res;
	r1_response_t r1;
	r3_response_t r3;
	r7_response_t r7;

	/* For CMD8. */
	uint8_t checkPattern = 0xAAU;
	uint8_t vhs = 0x01U; /* Voltage supply range. ~2.7v - 3.6v */

	/* For ACMD41. */
	uint8_t initSuccess = 0;
	uint32_t maxRetry = 10000;

	/* Prepare CMD0. */
	buildCommand(&cmdTok, CMD0, NULL, 1);
	/* Send CMD0. */
	selectDev(dev);
	res = sendCmd(dev, &cmdTok, &r1, NULL, R1_RESPONSE_WIDTH);
	deselectDev(dev);

	if((res != CMD_ACCEPTED) || ((r1 & R1_IN_IDLE) == 0)) {
		return 1; /* Error: CRC error or illegal command or card not in idle. */
	}

	/* Prepare CMD8. */
	buildCommand(&cmdTok, CMD8, (uint8_t[]) {0x00U, 0x00U, vhs, checkPattern}, 1);
	/* Send CMD8. */
	selectDev(dev);
	res = sendCmd(dev, &cmdTok, &r7.r1, r7.cic, R7_RESPONSE_WIDTH);
	deselectDev(dev);

	if((res == CMD_ACCEPTED) && (r7.r1 & R1_IN_IDLE)) { /* Accepted means SD card is ver2.00 or later. */

		/* Error: Idle bit not set or check pattern incorrect or host voltage supply not supported. */
		if((r7.cic[3] != checkPattern) || (r7.cic[2] != vhs)) {
			return 1;
		}

		/* Prepare initial CMD58. Initial cdm58 for VHS sanity check. */
		buildCommand(&cmdTok, CMD58, NULL, 1);
		/* Send CMD58. */
		selectDev(dev);
		res = sendCmd(dev, &cmdTok, &r3.r1, r3.ocr, R3_RESPONSE_WIDTH);
		deselectDev(dev);

		if(res != CMD_ACCEPTED || ((r1 & R1_IN_IDLE) != 1)) {
			return 1;
		}

		/* For VHS sanity check. */
		if((r3.ocr[1] | r3.ocr[2]) == 0) {
			return 1;
		}

		/* Wait until ACMD41 finishes initialization. */
		for(int i = 0; i < maxRetry; ++i) {
			/* Prepare CMD55. */
			buildCommand(&cmdTok, CMD55, NULL, 1);
			/* Send CMD55. */
			selectDev(dev);
			res = sendCmd(dev, &cmdTok, &r1, NULL, R1_RESPONSE_WIDTH);
			deselectDev(dev);

			if((res != CMD_ACCEPTED) || (r1 & R1_IN_IDLE) != 1) {
				return 1;
			}

			/* Prepare ACMD41. */
			buildCommand(&cmdTok, ACMD41, (uint8_t[]){0x40U, 0x00U, 0x00U, 0x00U}, 1);
			/* Send ACMD41. */
			selectDev(dev);
			res = sendCmd(dev, &cmdTok, &r1, NULL, R1_RESPONSE_WIDTH);
			deselectDev(dev);

			if(res != CMD_ACCEPTED) {
				return 1;
			}

			if((r1 & R1_IN_IDLE) == 0) {
				initSuccess = 1;
				break; /* Card finished initializing. */
			}
		}

		/* ACMD41 timeout. */
		if(!initSuccess) {
			return 1;
		}

		/* Prepare final CMD58. This is for identifying card capacity. */
		buildCommand(&cmdTok, CMD58, NULL, 1);

		/* Send CMD58. */
		selectDev(dev);
		res = sendCmd(dev, &cmdTok, &r3.r1, r3.ocr, R3_RESPONSE_WIDTH);
		deselectDev(dev);

		if((res != CMD_ACCEPTED) || (r1 & R1_IN_IDLE)) { /* Should not be in idle at this point. */
			return 1;
		}

		if((r3.ocr[0] & 0x80U) == 0) { /* Power up bit should be set at this point. */
			return 1;
		}

		/* Power up done and CCS is valid. */
		dev->ccs = (r3.ocr[0] & 0x40U) ? SDHC_SDXC : SDSC; /* 1 = High capacity card. 0 = Standard capacity card.*/
	}
	else if((res == ILLEGAL_CMD) && (r7.r1 & R1_IN_IDLE)) { /* Card is ver1.00 and does not support CMD8. */
		dev->ccs = SDSC; /* 0 = Standard capacity card. */

		/* Prepare initial CMD58. */
		buildCommand(&cmdTok, CMD58, NULL, 1);
		/* Send CMD58. */
		selectDev(dev);
		res = sendCmd(dev, &cmdTok, &r3.r1, r3.ocr, R3_RESPONSE_WIDTH);
		deselectDev(dev);

		if(res != CMD_ACCEPTED || ((r1 & R1_IN_IDLE) != 1)) {
			return 1;
		}

		/* Check if any voltage range bit is set. */
		if((r3.ocr[1] | r3.ocr[2]) == 0) {
			return 1;
		}

		/* Wait until ACMD41 finishes initialization. */
		for(int i = 0; i < maxRetry; ++i) {
			/* Prepare CMD55. */
			buildCommand(&cmdTok, CMD55, NULL, 1);
			/* Send CMD55. */
			selectDev(dev);
			res = sendCmd(dev, &cmdTok, &r1, NULL, R1_RESPONSE_WIDTH);
			deselectDev(dev);

			if((res != CMD_ACCEPTED) || (r1 & R1_IN_IDLE) != 1) {
				return 1;
			}

			/* Prepare ACMD41. */
			buildCommand(&cmdTok, ACMD41, NULL, 1); /* Argument can be 0 since HCS is ignored by SDSC. */
			/* Send ACMD41. */
			selectDev(dev);
			res = sendCmd(dev, &cmdTok, &r1, NULL, R1_RESPONSE_WIDTH);
			deselectDev(dev);

			if(res != CMD_ACCEPTED) {
				return 1;
			}

			if((r1 & R1_IN_IDLE) == 0) {
				initSuccess = 1;
				break; /* Card finished initializing. */
			}
		}
	}
	else {
		return 1; /* Failure due to CRC error or that card will is not in idle, or both. After CMD8. */
	}

	/* Add later: Checks for card lock and WP status. */


	/* Baud rate for other operation. fpclk = 16MHz/2 = 8 MHz. */
	dev->setBaudrate(dev->spiHandle, 0);


	dev->initialized = initSuccess;

	return 0; /* Success. */
} /* xSd_Init() END.*/

uint8_t xSd_Read_v2(const sdCard_instance_t *dev, uint32_t sector, uint32_t count, uint8_t* buffer) {
	if((count == 0) || (dev == NULL) || (buffer == NULL)) {
		return 1; /* Error. */
	}

	/* Ensure that address is MSB. */
	if(isLittleEndian) {
		uint32_t temp = sector;
		sector = ((temp & 0xFF000000U) >> 24) | ((temp & 0x00FF0000U) >> 8) |
				((temp & 0x000000FFU) << 24) | ((temp & 0x0000FF00U) << 8);
	}
	uint8_t address[4];
	memcpy(address, &sector, CMD_ARG_BYTE_LEN);

	command_token_t cmdTok;
	r1_response_t r1;
	CMDRESULT res;
	uint8_t startTok;
	uint8_t dataReady = 0;
	uint8_t dummyByte[DATA_TOKEN_WIDTH];
	uint8_t dataCrc[2]; /* 16-bit CRC. */

	memset(dummyByte, SD_DUMMY_BYTE, DATA_TOKEN_WIDTH);

	selectDev(dev); /* CS pin LOW. */
	if(cardIsBusy(dev)) {
		return 1;
	}
	deselectDev(dev); /* CS pin HIGH. */

	if(dev->ccs == SDSC) {
		/* Send CMD16 to set block length to fixed 512 bytes. */
		buildCommand(&cmdTok, CMD16, (uint8_t[]) {0x00U, 0x00U, 0x02U, 0x00}, 1);
		selectDev(dev); /* CS pin LOW. */
		res = sendCmd(dev, &cmdTok, &r1, NULL, R1_RESPONSE_WIDTH);
		deselectDev(dev); /* CS pin HIGH. */
		if((res != CMD_ACCEPTED) || (r1 & R1_IN_IDLE)) {
			return 1;
		}
	}

	selectDev(dev); /* CS pin LOW. */
	if(cardIsBusy(dev)) {
		return 1;
	}
	deselectDev(dev); /* CS pin HIGH. */

	selectDev(dev); /* CS pin LOW. */
	if(count == 1) { /* Single-block read command. */
		buildCommand(&cmdTok, CMD17, address, 1);
		res = sendCmd(dev, &cmdTok, &r1, NULL, R1_RESPONSE_WIDTH);
		if((res != CMD_ACCEPTED) || (r1 & R1_IN_IDLE) ||
		   (r1 & R1_PARAMETER_ERROR) || (r1 & R1_ADDRESS_ERROR)) {
			deselectDev(dev); /* CS pin HIGH. */
			return 1;
		}

		/* Fetch start token from card. */
		for(int i = 0; i < READ_WRITE_RETRY_COUNT; ++i) {
			dev->spiTransmitReceive(dev->spiHandle, dummyByte, &startTok, 1);
			if(startTok == SINGLE_BLOCK_READ_START_TOKEN) {
				dataReady = 1;
				break;
			}
		}

		/* Fetch the 512-byte data block, if ready. */
		if(dataReady) {
			dev->spiTransmitReceive(dev->spiHandle, dummyByte, buffer, 512);
			dev->spiTransmitReceive(dev->spiHandle, dummyByte, dataCrc, 2);

			if(checkReadCrc(buffer, dataCrc) != 0) {
				deselectDev(dev); /* CS pin HIGH. */
				return 1;
			}
		}
		else { /* Timeout for start token. */
			/* Read error. Check which flag is set. For now, just return 1. */
			deselectDev(dev); /* CS pin HIGH. */
			return 1;
		}
	}
	else { /* Multiple-block read command. */
		buildCommand(&cmdTok, CMD18, address, 1);
		res = sendCmd(dev, &cmdTok, &r1, NULL, R1_RESPONSE_WIDTH);
		if((res != CMD_ACCEPTED) || (r1 & R1_IN_IDLE) ||
		   (r1 & R1_PARAMETER_ERROR) || (r1 & R1_ADDRESS_ERROR)) {
			deselectDev(dev); /* CS pin HIGH. */
			return 1;
		}

		/* Fetch multiple data blocks. */
		for(int i = 0; i < count; ++i) {
			/* Fetch start token from card. */
			for(int i = 0; i < READ_WRITE_RETRY_COUNT; ++i) {
				dev->spiTransmitReceive(dev->spiHandle, dummyByte, &startTok, 1);
				if(startTok == MULTIPLE_BLOCK_READ_START_TOKEN) {
					dataReady = 1;
					break;
				}
			}

			/* Fetch actual data block and its CRC. */
			if(dataReady) {
				dev->spiTransmitReceive(dev->spiHandle, dummyByte, buffer, 512);
				dev->spiTransmitReceive(dev->spiHandle, dummyByte, dataCrc, 2);

				if(checkReadCrc(buffer, dataCrc) != 0) {
					deselectDev(dev); /* CS pin HIGH. */
					return 1;
				}
			}
			else { /* Timeout for start token. */
				/* Read error. Check which flag is set. For now, just return 1. */
				deselectDev(dev); /* CS pin HIGH. */
				return 1;
			}

			/* Advance pointer to data as necessary. */
			buffer += DATA_TOKEN_WIDTH;
		}

		/* Send STOP transmission command. */
		buildCommand(&cmdTok, CMD12, NULL, 1);
		res = sendCmd(dev, &cmdTok, &r1, NULL, R1_RESPONSE_WIDTH);
		if((res != CMD_ACCEPTED) || (r1 & R1_IN_IDLE)) {
			deselectDev(dev); /* CS pin HIGH. */
			return 1;
		}
	}
	deselectDev(dev); /* CS pin HIGH. */
	return 0; /* Success. */
} /* xSd_Read_v2() END.*/

/* To do: For both read and write function, ensure there is a failure mechanism if timeout occurs. */
uint8_t xSd_Write_v2(const sdCard_instance_t *dev, uint32_t sector, uint32_t count, const uint8_t* buffer) {
	if((count == 0) || (dev == NULL) || (buffer == NULL)) {
		return 1; /* Error. */
	}

	/* Ensure that address is MSB. */
	if(isLittleEndian) {
		uint32_t temp = sector;
		sector = ((temp & 0xFF000000U) >> 24) | ((temp & 0x00FF0000U) >> 8) |
				((temp & 0x000000FFU) << 24) | ((temp & 0x0000FF00U) << 8);
	}

	uint8_t address[4];
	memcpy(address, &sector, CMD_ARG_BYTE_LEN);

	CMDRESULT res;
	command_token_t cmdTok;
	r1_response_t r1;
	uint8_t dummyByte = SD_DUMMY_BYTE;
	uint8_t responseTok;
	uint8_t startTok;
	uint8_t dataCrc[2]; /* 16-bit CRC. */
	data_write_response_token_t dataWriteRes;

//	MULTIPLE_BLOCK_WRITE_START_TOKEN
//	MULTIPLE_BLOCK_WRITE_STOP_TOKEN

	selectDev(dev); /* CS pin LOW. */
	if(cardIsBusy(dev)) {
		return 1;
	}
	deselectDev(dev); /* CS pin HIGH. */

	if(dev->ccs == SDSC) {
		/* Send CMD16 to set block length to fixed 512 bytes. */
		buildCommand(&cmdTok, CMD16, (uint8_t[]) {0x00U, 0x00U, 0x02U, 0x00}, 1);
		selectDev(dev); /* CS pin LOW. */
		res = sendCmd(dev, &cmdTok, &r1, NULL, R1_RESPONSE_WIDTH);
		deselectDev(dev); /* CS pin HIGH. */
		if((res != CMD_ACCEPTED) || (r1 & R1_IN_IDLE)) {
			return 1;
		}
	}

	selectDev(dev); /* CS pin LOW. */
	if(cardIsBusy(dev)) {
		return 1;
	}
	deselectDev(dev); /* CS pin HIGH. */

	selectDev(dev); /* CS pin LOW. */
	if(count == 1) { /* Single-block write. */
		/* Send CMD24 single-block write command. */
		buildCommand(&cmdTok, CMD24, address, 1);
		res = sendCmd(dev, &cmdTok, &r1, NULL, R1_RESPONSE_WIDTH);
		if((res != CMD_ACCEPTED) || (r1 & R1_IN_IDLE) ||
		   (r1 & R1_PARAMETER_ERROR) || (r1 & R1_ADDRESS_ERROR)) {
			deselectDev(dev); /* CS pin HIGH. */
			return 1;
		}

		/* Build data crc. */
		buildDataCrc(buffer, DATA_TOKEN_WIDTH, dataCrc, 2);

		startTok = SINGLE_BLOCK_WRITE_START_TOKEN;
		/* Send start token. */
		dev->spiTransmit(dev->spiHandle, &startTok, 1);
		/* Send actual data. */
		dev->spiTransmit(dev->spiHandle, buffer, DATA_TOKEN_WIDTH);
		/* Send data CRC16. */
		dev->spiTransmit(dev->spiHandle, dataCrc, 2);

		/* Fetch response until valid response format is received. */
		for(int i = 0; i < READ_WRITE_RETRY_COUNT; ++i) {
			dev->spiTransmitReceive(dev->spiHandle, &dummyByte, &responseTok, 1);

			/* Bit 4 and 0. */
			if(((responseTok & 0x10U) == 0) && ((responseTok & 0x01U) == 1)) {
				break;
			}
		}

		if(((responseTok & 0x10U) != 0) && ((responseTok & 0x01U) != 1)) {
			deselectDev(dev); /* CS pin HIGH. */
			return 1;
		}

		/* Wait for card to finish programming accepted data. Card pulls down MISO line while busy. */
		if(cardIsBusy(dev)) {
			deselectDev(dev); /* CS pin HIGH. */
			return 1;
		}

		dataWriteRes = (responseTok & 0x1FU);
		if(dataWriteRes != WR_DATA_ACCEPTED) {
#ifdef DEBUG_FAIL_WRITE
			/* To be implemented in later versions. For now, just return 1 as failure. */
			/* Get detailed cause of failure using CMD13. */
			/* Get well written blocks using ACMD22 if necessary. */
#endif /* DEBUG_FAIL_WRITE. */
			deselectDev(dev); /* CS pin HIGH. */
			return 1;
		}
	}
	else { /* Multiple-block write. */
		uint8_t writeSuccess = 1;

		/* Send CMD25 multiple-block write command. */
		buildCommand(&cmdTok, CMD25, address, 1);
		res = sendCmd(dev, &cmdTok, &r1, NULL, R1_RESPONSE_WIDTH);
		if((res != CMD_ACCEPTED) || (r1 & R1_IN_IDLE) ||
		   (r1 & R1_PARAMETER_ERROR) || (r1 & R1_ADDRESS_ERROR)) {
			deselectDev(dev); /* CS pin HIGH. */
			return 1;
		}

		startTok = MULTIPLE_BLOCK_WRITE_START_TOKEN;

		for(int i = 0; i < count; ++i) {
			/* Build data crc. */
			buildDataCrc(buffer, DATA_TOKEN_WIDTH, dataCrc, 2);

			/* Send start token. */
			dev->spiTransmit(dev->spiHandle, &startTok, 1);
			/* Send actual data. */
			dev->spiTransmit(dev->spiHandle, buffer, DATA_TOKEN_WIDTH);
			/* Send data CRC16. */
			dev->spiTransmit(dev->spiHandle, dataCrc, 2);

			/* Fetch response until valid response format is received. */
			for(int i = 0; i < READ_WRITE_RETRY_COUNT; ++i) {
				dev->spiTransmitReceive(dev->spiHandle, &dummyByte, &responseTok, 1);

				/* Bit 4 and 0: Valid response format. */
				if(((responseTok & 0x10U) == 0) && ((responseTok & 0x01U) == 1)) {
					break;
				}
			}

			/* If no valid response format. */
			if(((responseTok & 0x10U) != 0) && ((responseTok & 0x01U) != 1)) {
				deselectDev(dev); /* CS pin HIGH. */
				return 1;
			}

			/* Wait for card to finish programming accepted data. Card pulls down MISO line while busy. */
			if(cardIsBusy(dev)) {
				deselectDev(dev); /* CS pin HIGH. */
				return 1;
			}

			dataWriteRes = (responseTok & 0x1FU);
			if(dataWriteRes != WR_DATA_ACCEPTED) {
#ifdef DEBUG_FAIL_WRITE
			/* To be implemented in later versions. For now, just return 1 as failure. */
			/* Get detailed cause of failure using CMD13. */
			/* Get well written blocks using ACMD22 if necessary. */
#endif /* DEBUG_FAIL_WRITE. */
				writeSuccess = 0;
				break;
			}

			/* Advance pointer to data as necessary. */
			buffer += DATA_TOKEN_WIDTH;
		}

		/* Use appropriate stop method. */
		if(writeSuccess) {
			/* Send STOP token to end transmission. */
			uint8_t stopTok = MULTIPLE_BLOCK_WRITE_STOP_TOKEN;

			/* Send stop token. */
			dev->spiTransmit(dev->spiHandle, &stopTok, 1);

			/* Wait for card to finish programming accepted data. Card pulls down MISO line while busy. */
			if(cardIsBusy(dev)) { /* Card is busy for too long. Consider it as failure. */
				deselectDev(dev); /* CS pin HIGH. */
				return 1;
			}
		}
		else { /* Write failed. */
			/* Send CMD12 to force stop transmission. */
			buildCommand(&cmdTok, CMD12, NULL, 1);
			res = sendCmd(dev, &cmdTok, &r1, NULL, R1_RESPONSE_WIDTH);
			deselectDev(dev); /* CS pin HIGH. */
			return 1;
		}
	}

	deselectDev(dev); /* CS pin HIGH. */
	return 0;
} /* xSd_Write_v2() END.*/

uint8_t xSd_Busy_v2(const sdCard_instance_t *dev) {

	return 0;
}


