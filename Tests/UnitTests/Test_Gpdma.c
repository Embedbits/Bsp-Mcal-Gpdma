/**
 * \author Mr.Nobody
 * \file Test_Gpdma.c
 * \ingroup Gpdma
 * \brief Unit tests of General Purpose DMA (GPDMA) module.
 *
 * Gpdma.c and Gpdma_Tl.c are compiled unchanged with real LL drivers. GPDMA
 * registers are emulated by RegMem, transfer lists (linked-list nodes) are placed
 * in emulated SRAM (32-bit addresses as on MCU). RCC and NVIC modules are mocked,
 * channel ISR registered in NVIC is captured by stub and called directly.
 *
 * \note Flag clear register (CFCR) is write-1-to-clear on HW, emulated register
 *       keeps written value - tests check that the flag bit was written.
 *
 * \note STM32H7: tests are built for STM32H7R / STM32H7S only (GPDMA1 + HPDMA1, 16 channels,
 *       channels 12 - 15 with 2D addressing) - classic STM32H7 lines have no GPDMA.
 */

/* ============================= INCLUDES =================================== */
#include "unity.h"                          /* Unity testing framework        */
#include "UtCommon.h"                       /* Common test helpers            */
#include "RegMem.h"                         /* Register memory emulation      */
#include "Gpdma_Port.h"                     /* Module under test              */
#include "MockRcc_Port.h"                   /* RCC module mock                */
#include "MockNvic_Port.h"                  /* NVIC module mock               */
#include "Stm32_dma.h"                      /* GPDMA registers definition     */
#include "Stm32_usart.h"                    /* USART1 data register address   */
/* ============================= TYPEDEFS =================================== */

/* ======================= FORWARD DECLARATIONS ============================= */

static nvic_RequestState_t  Ut_Gpdma_NvicSetHandlerStub ( nvic_PeriphIrqList_t irqId, const nvic_IsrCallback_t irqHandler, int callCnt );
static void                 Ut_Gpdma_TcCallback         ( void );
static void                 Ut_Gpdma_HtCallback         ( void );
static void                 Ut_Gpdma_ErrCallback        ( gpdma_ErrorMaskId_t errorId );
static void                 Ut_Gpdma_Get_XferConfig     ( gpdma_TransferConfig_t * const xferConfig );
static void                 Ut_Gpdma_Get_Config         ( gpdma_ConfigStruct_t * const config, gpdma_ChannelId_t channelId, uint32_t sramOffset );
static void                 Ut_Gpdma_Expect_ClockActivation( rcc_FunctionState_t clockState );

/* ========================= SYMBOLIC CONSTANTS ============================= */

/** Channel used by register tests - supports 2D addressing */
#define UT_GPDMA_CH_2D                      ( GPDMA_CHANNEL_12 )

/** Channel used by initialization tests - linear addressing only */
#define UT_GPDMA_CH_LINEAR                  ( GPDMA_CHANNEL_2 )

/** Source buffer address in emulated SRAM */
#define UT_GPDMA_SRC_ADDR                   ( REGMEM_SRAM_BASE + 0x1000u )

/** Offset of transfer list of the first channel in emulated SRAM */
#define UT_GPDMA_LIST_OFFSET_A              ( 0x8000u )

/** Offset of transfer list of the second channel in emulated SRAM */
#define UT_GPDMA_LIST_OFFSET_B              ( 0x8400u )

/** Block size used by tests (bytes) */
#define UT_GPDMA_BLOCK_SIZE                 ( 16u )

/** Mask of upper half of 32-bit address (linked-list base address) */
#define UT_GPDMA_UPPER_HALF_MASK            ( 0xFFFF0000u )

/* ============================== MACROS ==================================== */

/** Channel register block of GPDMA1 */
#define UT_GPDMA1_CH( channel )             ( (DMA_Channel_TypeDef *)( (uintptr_t)GPDMA1_Channel0 + \
                                              ( (uintptr_t)GPDMA1_Channel1 - (uintptr_t)GPDMA1_Channel0 ) * (uint32_t)( channel ) ) )

/** Channel register block of HPDMA1 */
#define UT_HPDMA1_CH( channel )             ( (DMA_Channel_TypeDef *)( (uintptr_t)HPDMA1_Channel0 + \
                                              ( (uintptr_t)HPDMA1_Channel1 - (uintptr_t)HPDMA1_Channel0 ) * (uint32_t)( channel ) ) )

/** Set - Get round trip of channel configuration function pair */
#define UT_GPDMA_ROUNDTRIP( setFn, getFn, type, value )                                             \
    do                                                                                              \
    {                                                                                               \
        type readValue = (type)0;                                                                   \
        TEST_ASSERT_EQUAL_MESSAGE( GPDMA_REQUEST_OK, setFn( GPDMA_PERIPH_1, UT_GPDMA_CH_2D, ( value ) ), #setFn );      \
        TEST_ASSERT_EQUAL_MESSAGE( GPDMA_REQUEST_OK, getFn( GPDMA_PERIPH_1, UT_GPDMA_CH_2D, &readValue ), #getFn );     \
        TEST_ASSERT_EQUAL_MESSAGE( ( value ), readValue, #getFn " value" );                         \
    } while( 0 )

/** Set - Get round trip of transfer list node function pair (node in emulated SRAM) */
#define UT_GPDMA_LIST_ROUNDTRIP( channelType, setFn, getFn, type, value )                           \
    do                                                                                              \
    {                                                                                               \
        volatile gpdma_XferList_t * const node = REGMEM_SRAM_PTR( volatile gpdma_XferList_t, UT_GPDMA_LIST_OFFSET_A ); \
        type readValue = (type)0;                                                                   \
        TEST_ASSERT_EQUAL_MESSAGE( GPDMA_REQUEST_OK, setFn( node, ( channelType ), ( value ) ), #setFn );          \
        TEST_ASSERT_EQUAL_MESSAGE( GPDMA_REQUEST_OK, getFn( node, ( channelType ), &readValue ), #getFn );         \
        TEST_ASSERT_EQUAL_MESSAGE( ( value ), readValue, #getFn " value" );                         \
    } while( 0 )

/* ========================= EXPORTED VARIABLES ============================= */

/**
 * Linker script symbols referenced by Gpdma.c (FLASH / RAM location checks used
 * for default port selection). Host variables - addresses do not match MCU
 * memory map, port selection is not checked by these tests.
 */
uint32_t _flash_start;
uint32_t _flash_end;
uint32_t _ram_start;
uint32_t _ram_end;
uint32_t _ram_d2_start;
uint32_t _ram_d2_end;

/* ========================== LOCAL VARIABLES =============================== */

static nvic_IsrCallback_t   utGpdma_ChannelIsr;
static uint32_t             utGpdma_TcCnt;
static uint32_t             utGpdma_HtCnt;
static uint32_t             utGpdma_ErrCnt;
static gpdma_ErrorMaskId_t  utGpdma_LastError;

/** Transfer configurations (configuration is copied into list nodes by Init) */
static gpdma_TransferConfig_t utGpdma_XferConfig[ 1 ];

/* ============================ TEST FIXTURE ================================ */

void setUp( void )
{
    TEST_ASSERT_EQUAL( REGMEM_REQUEST_OK, RegMem_Reset() );

    utGpdma_ChannelIsr = GPDMA_NULL_PTR;
    utGpdma_TcCnt      = 0u;
    utGpdma_HtCnt      = 0u;
    utGpdma_ErrCnt     = 0u;
    utGpdma_LastError  = GPDMA_ERROR_ALL;

    Nvic_Set_PeriphIrq_Handler_Stub( Ut_Gpdma_NvicSetHandlerStub );
}


void tearDown( void )
{
    /* Mocks are verified by generated runner */
}

/* ========================== MODULE VERSION ================================ */

/**
 * \brief   Gpdma_Get_ModuleVersion() returns version of the module.
 *
 * \details Reads the module version structure.
 *
 * \par Expected results
 * - Major version is 1.
 */
void Ut_Gpdma_Get_ModuleVersion_ReturnsVersion( void )
{
    gpdma_ModuleVersion_t version = Gpdma_Get_ModuleVersion();

    TEST_ASSERT_EQUAL_UINT8( 1u, version.Major );
}


/**
 * \brief   Gpdma_Get_DefaultConfig() fills default channel configuration.
 *
 * \details Reads default configuration, then calls the function with GPDMA_NULL_PTR.
 *
 * \par Expected results
 * - GPDMA_REQUEST_OK, GPDMA1, channel 0, list access mode append, no transfer
 *   list, no transfer complete callback.
 * - GPDMA_NULL_PTR pointer: GPDMA_REQUEST_ERROR.
 */
void Ut_Gpdma_Get_DefaultConfig_ReturnsDefaults( void )
{
    gpdma_ConfigStruct_t config;

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_DefaultConfig( &config ) );

    TEST_ASSERT_EQUAL( GPDMA_PERIPH_1,                    config.PeriphId );
    TEST_ASSERT_EQUAL( GPDMA_CHANNEL_0,                   config.ChannelId );
    TEST_ASSERT_EQUAL( GPDMA_TRANSFER_LIST_ACCESS_APPEND, config.XferListAccessMode );
    TEST_ASSERT_NULL( config.XferList );
    TEST_ASSERT_NULL( config.TransferCompleteIsr );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Get_DefaultConfig( GPDMA_NULL_PTR ) );
}

/* ============================ CHANNEL STATE =============================== */

/**
 * \brief   Gpdma_Set_ChannelActive() / Gpdma_Set_ChannelInactive() control channel enable.
 *
 * \details Activates channel 3, reads its state, then deactivates it.
 *
 * \par Expected results
 * - Activation: CCR.EN of channel 3 set, neighbour channel 2 untouched, state ACTIVE.
 * - Deactivation (suspension reported by CSR.SUSPF): CCR.SUSP and CCR.RESET set
 *   (EN is cleared by HW), SUSPF clear written.
 */
void Ut_Gpdma_Set_ChannelActiveInactive_TogglesEnableBit( void )
{
    gpdma_FunctionState_t state = GPDMA_FUNCTION_INACTIVE;

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_ChannelActive( GPDMA_PERIPH_1, GPDMA_CHANNEL_3 ) );
    TEST_ASSERT_BITS_HIGH( DMA_CCR_EN, UT_GPDMA1_CH( GPDMA_CHANNEL_3 )->CCR );
    TEST_ASSERT_BITS_LOW( DMA_CCR_EN, UT_GPDMA1_CH( GPDMA_CHANNEL_2 )->CCR );    /* Neighbour channel */
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_ChannelState( GPDMA_PERIPH_1, GPDMA_CHANNEL_3, &state ) );
    TEST_ASSERT_EQUAL( GPDMA_FUNCTION_ACTIVE, state );

    /* Emulated HW: suspension is effective, channel is reset after it, EN is cleared by HW */
    UT_GPDMA1_CH( GPDMA_CHANNEL_3 )->CSR = DMA_CSR_SUSPF;

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_ChannelInactive( GPDMA_PERIPH_1, GPDMA_CHANNEL_3 ) );
    TEST_ASSERT_BITS_HIGH( DMA_CCR_SUSP | DMA_CCR_RESET, UT_GPDMA1_CH( GPDMA_CHANNEL_3 )->CCR );
    TEST_ASSERT_BITS_HIGH( DMA_CFCR_SUSPF, UT_GPDMA1_CH( GPDMA_CHANNEL_3 )->CFCR );
}


/**
 * \brief   Gpdma_Set_ChannelInactive() does not reset enabled channel before its
 *          suspension is effective.
 *
 * \details Enabled channel never reports suspension (CSR.SUSPF stays 0) - e.g. a burst
 *          transfer that does not finish.
 *
 * \par Expected results
 * - GPDMA_REQUEST_ERROR, CCR.SUSP set, CCR.RESET not written (HW would ignore it).
 */
void Ut_Gpdma_Set_ChannelInactive_SuspendNotEffective_ReturnsError( void )
{
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_ChannelActive( GPDMA_PERIPH_1, GPDMA_CHANNEL_3 ) );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_ChannelInactive( GPDMA_PERIPH_1, GPDMA_CHANNEL_3 ) );
    TEST_ASSERT_BITS_HIGH( DMA_CCR_SUSP,  UT_GPDMA1_CH( GPDMA_CHANNEL_3 )->CCR );
    TEST_ASSERT_BITS_LOW ( DMA_CCR_RESET, UT_GPDMA1_CH( GPDMA_CHANNEL_3 )->CCR );
}


/**
 * \brief   Gpdma_Set_ChannelInactive() resets disabled channel without suspension.
 *
 * \details Channel 3 is not enabled.
 *
 * \par Expected results
 * - GPDMA_REQUEST_OK, CCR.RESET set, CCR.SUSP not set.
 */
void Ut_Gpdma_Set_ChannelInactive_DisabledChannel_ResetOnly( void )
{
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_ChannelInactive( GPDMA_PERIPH_1, GPDMA_CHANNEL_3 ) );
    TEST_ASSERT_BITS_HIGH( DMA_CCR_RESET, UT_GPDMA1_CH( GPDMA_CHANNEL_3 )->CCR );
    TEST_ASSERT_BITS_LOW ( DMA_CCR_SUSP,  UT_GPDMA1_CH( GPDMA_CHANNEL_3 )->CCR );
}


/**
 * \brief   Gpdma_Set_PauseActive() / Gpdma_Set_PauseInactive() control channel suspend.
 *
 * \details Pauses channel 1, reads pause state, then resumes the channel.
 *
 * \par Expected results
 * - Pause: CCR.SUSP set, pause state ACTIVE.
 * - Resume: CCR.SUSP cleared.
 */
void Ut_Gpdma_Set_PauseActiveInactive_TogglesSuspendBit( void )
{
    gpdma_FunctionState_t state = GPDMA_FUNCTION_INACTIVE;

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_PauseActive( GPDMA_PERIPH_1, GPDMA_CHANNEL_1 ) );
    TEST_ASSERT_BITS_HIGH( DMA_CCR_SUSP, UT_GPDMA1_CH( GPDMA_CHANNEL_1 )->CCR );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_PauseState( GPDMA_PERIPH_1, GPDMA_CHANNEL_1, &state ) );
    TEST_ASSERT_EQUAL( GPDMA_FUNCTION_ACTIVE, state );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_PauseInactive( GPDMA_PERIPH_1, GPDMA_CHANNEL_1 ) );
    TEST_ASSERT_BITS_LOW( DMA_CCR_SUSP, UT_GPDMA1_CH( GPDMA_CHANNEL_1 )->CCR );
}


/**
 * \brief   Channel functions reject invalid arguments.
 *
 * \details Calls channel functions with invalid peripheral, invalid channel, GPDMA_NULL_PTR
 *          read pointer, invalid priority / data size / direction / trigger type
 *          and burst length 0 and above maximum.
 *
 * \par Expected results
 * - GPDMA_REQUEST_ERROR is returned in all cases.
 * - CCR, CTR1 and CTR2 of channel 0 are not written.
 */
void Ut_Gpdma_ChannelFunctions_InvalidArgs_ReturnError( void )
{
    gpdma_FunctionState_t state = GPDMA_FUNCTION_INACTIVE;
    gpdma_Priority_t      prio  = GPDMA_PRIORITY_LOW;

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_ChannelActive( GPDMA_PERIPH_CNT, GPDMA_CHANNEL_0 ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_ChannelActive( GPDMA_PERIPH_1,   GPDMA_CHANNEL_CNT ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Get_ChannelState( GPDMA_PERIPH_1,    GPDMA_CHANNEL_0, GPDMA_NULL_PTR ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Get_ChannelState( GPDMA_PERIPH_1,    GPDMA_CHANNEL_CNT, &state ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_Priority( GPDMA_PERIPH_1,        GPDMA_CHANNEL_0, GPDMA_PRIORITY_CNT ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Get_Priority( GPDMA_PERIPH_1,        GPDMA_CHANNEL_CNT, &prio ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_SourceDataSize( GPDMA_PERIPH_1,  GPDMA_CHANNEL_0, GPDMA_DATA_SIZE_CNT ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_Direction( GPDMA_PERIPH_1,       GPDMA_CHANNEL_0, GPDMA_DIR_CNT ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_TriggerType( GPDMA_PERIPH_1,     GPDMA_CHANNEL_0, GPDMA_TRG_TYPE_CNT ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_SourceBurstLength( GPDMA_PERIPH_1, GPDMA_CHANNEL_0, GPDMA_MAX_BURST_LEN + 1u ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_SourceBurstLength( GPDMA_PERIPH_1, GPDMA_CHANNEL_0, 0u ) );

    /* No register written by rejected requests */
    TEST_ASSERT_EQUAL_HEX32( 0u, UT_GPDMA1_CH( GPDMA_CHANNEL_0 )->CCR );
    TEST_ASSERT_EQUAL_HEX32( 0u, UT_GPDMA1_CH( GPDMA_CHANNEL_0 )->CTR1 );
    TEST_ASSERT_EQUAL_HEX32( 0u, UT_GPDMA1_CH( GPDMA_CHANNEL_0 )->CTR2 );
}

/* ======================== CHANNEL CONFIGURATION =========================== */

/**
 * \brief   All channel configuration setters and getters are consistent.
 *
 * \details For every Set / Get pair of channel 6 (2D capable) writes a non-default
 *          value and reads it back: priority, execution mode, source / destination /
 *          configuration port, data sizes, data operations, trigger type / source /
 *          mode, request source, direction, addresses, address modes, burst
 *          lengths, block size, block repeat count and list base address.
 *
 * \par Expected results
 * - Every setter and getter returns GPDMA_REQUEST_OK, read value equals written value.
 */
void Ut_Gpdma_ChannelConfig_SetGet_RoundTrip( void )
{
    UT_GPDMA_ROUNDTRIP( Gpdma_Set_Priority,               Gpdma_Get_Priority,               gpdma_Priority_t,      GPDMA_PRIORITY_HIGH );
    UT_GPDMA_ROUNDTRIP( Gpdma_Set_XferExecMode,           Gpdma_Get_XferExecMode,           gpdma_XferExecMode_t,  GPDMA_XFER_EXEC_CONTINUOUS );
    UT_GPDMA_ROUNDTRIP( Gpdma_Set_SourcePort,             Gpdma_Get_SourcePort,             gpdma_PortId_t,        GPDMA_PORT_1 );
    UT_GPDMA_ROUNDTRIP( Gpdma_Set_DestinationPort,        Gpdma_Get_DestinationPort,        gpdma_PortId_t,        GPDMA_PORT_1 );
    UT_GPDMA_ROUNDTRIP( Gpdma_Set_ConfigurationPort,      Gpdma_Get_ConfigurationPort,      gpdma_PortId_t,        GPDMA_PORT_1 );
    UT_GPDMA_ROUNDTRIP( Gpdma_Set_SourceDataSize,         Gpdma_Get_SourceDataSize,         gpdma_DataSize_t,      GPDMA_DATA_SIZE_32BITS );
    UT_GPDMA_ROUNDTRIP( Gpdma_Set_DestinationDataSize,    Gpdma_Get_DestinationDataSize,    gpdma_DataSize_t,      GPDMA_DATA_SIZE_16BITS );
    UT_GPDMA_ROUNDTRIP( Gpdma_Set_SourceDataOp,           Gpdma_Get_SourceDataOp,           gpdma_SrcDataOp_t,     GPDMA_SRC_DATA_BYTE_SWAP );
    UT_GPDMA_ROUNDTRIP( Gpdma_Set_DestinationDataOp,      Gpdma_Get_DestinationDataOp,      gpdma_DestDataOp_t,    GPDMA_DEST_DATA_BYTE_2BYTES_SWAP );
    UT_GPDMA_ROUNDTRIP( Gpdma_Set_TriggerType,            Gpdma_Get_TriggerType,            gpdma_TrgType_t,       GPDMA_TRG_FALLING );
    UT_GPDMA_ROUNDTRIP( Gpdma_Set_TriggerSource,          Gpdma_Get_TriggerSource,          gpdma_TrgSrcId_t,      GPDMA_TRG_TIM3_TRGO );
    UT_GPDMA_ROUNDTRIP( Gpdma_Set_TriggerMode,            Gpdma_Get_TriggerMode,            gpdma_TriggerMode_t,   GPDMA_TRIGGER_SINGLE );
    UT_GPDMA_ROUNDTRIP( Gpdma_Set_RequestSource,          Gpdma_Get_RequestSource,          gpdma_PeriphReqId_t,   GPDMA_REQ_USART1_TX );
    UT_GPDMA_ROUNDTRIP( Gpdma_Set_Direction,              Gpdma_Get_Direction,              gpdma_Direction_t,     GPDMA_DIR_MEMORY_TO_PERIPH );
    UT_GPDMA_ROUNDTRIP( Gpdma_Set_SourceAddr,             Gpdma_Get_SourceAddr,             gpdma_SrcAddr_t,       UT_GPDMA_SRC_ADDR );
    UT_GPDMA_ROUNDTRIP( Gpdma_Set_DestinationAddr,        Gpdma_Get_DestinationAddr,        gpdma_DstAddr_t,       UT_GPDMA_SRC_ADDR + 0x100u );
    UT_GPDMA_ROUNDTRIP( Gpdma_Set_SourceAddrMode,         Gpdma_Get_SourceAddrMode,         gpdma_AddrMode_t,      GPDMA_ADDR_INCREMENT );
    UT_GPDMA_ROUNDTRIP( Gpdma_Set_DestinationAddrMode,    Gpdma_Get_DestinationAddrMode,    gpdma_AddrMode_t,      GPDMA_ADDR_INCREMENT );
    UT_GPDMA_ROUNDTRIP( Gpdma_Set_SourceBurstLength,      Gpdma_Get_SourceBurstLength,      gpdma_BurstLength_t,   4u );
    UT_GPDMA_ROUNDTRIP( Gpdma_Set_DestinationBurstLength, Gpdma_Get_DestinationBurstLength, gpdma_BurstLength_t,   GPDMA_MAX_BURST_LEN );
    UT_GPDMA_ROUNDTRIP( Gpdma_Set_BlockSize,              Gpdma_Get_BlockSize,              gpdma_BlockSize_t,     UT_GPDMA_BLOCK_SIZE );
    UT_GPDMA_ROUNDTRIP( Gpdma_Set_BlockRepeatCount,       Gpdma_Get_BlockRepeatCount,       gpdma_BlockRep_t,      3u );
    UT_GPDMA_ROUNDTRIP( Gpdma_Set_XferListBaseAddr,       Gpdma_Get_XferListBaseAddr,       gpdma_DataAddr_t,      REGMEM_SRAM_BASE );
}


/**
 * \brief   Gpdma_Set_BlockRepeatCount() rejects invalid identifiers.
 *
 * \note    Bug AB#957: the channel configuration was read before the identifier range
 *          check (out of bounds read), repeat count 0 returned OK for invalid identifiers.
 *
 * \par Expected results
 * - Invalid peripheral / channel: GPDMA_REQUEST_ERROR also for repeat count 0.
 * - Linear channel without 2D addressing: count 0 OK (no repetition), count 1 error.
 */
void Ut_Gpdma_Set_BlockRepeatCount_InvalidIds_ReturnsError( void )
{
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_BlockRepeatCount( GPDMA_PERIPH_CNT, GPDMA_CHANNEL_0,   1u ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_BlockRepeatCount( GPDMA_PERIPH_CNT, GPDMA_CHANNEL_0,   0u ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_BlockRepeatCount( GPDMA_PERIPH_1,   GPDMA_CHANNEL_CNT, 0u ) );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK,    Gpdma_Set_BlockRepeatCount( GPDMA_PERIPH_1,   GPDMA_CHANNEL_0,   0u ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_BlockRepeatCount( GPDMA_PERIPH_1,   GPDMA_CHANNEL_0,   1u ) );
}


/**
 * \brief   Gpdma_Get_FifoLevel() returns CSR.FIFOL of the channel.
 *
 * \details Presets CSR of channel UT_GPDMA_CH_LINEAR with FIFO level 5 and the TC flag,
 *          reads the level; calls the getter with invalid identifiers and GPDMA_NULL_PTR.
 *
 * \par Expected results
 * - FIFO level 5 (other CSR bits are not part of the level).
 * - Invalid peripheral / channel, GPDMA_NULL_PTR pointer: GPDMA_REQUEST_ERROR.
 */
void Ut_Gpdma_Get_FifoLevel_ChannelFifo_LevelReturned( void )
{
    gpdma_FifoLevel_t fifoLevel = 0u;

    UT_GPDMA1_CH( UT_GPDMA_CH_LINEAR )->CSR = ( 5u << DMA_CSR_FIFOL_Pos ) | DMA_CSR_TCF;

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_FifoLevel( GPDMA_PERIPH_1, UT_GPDMA_CH_LINEAR, &fifoLevel ) );
    TEST_ASSERT_EQUAL_UINT16( 5u, fifoLevel );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Get_FifoLevel( GPDMA_PERIPH_CNT, UT_GPDMA_CH_LINEAR, &fifoLevel ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Get_FifoLevel( GPDMA_PERIPH_1, GPDMA_CHANNEL_CNT, &fifoLevel ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Get_FifoLevel( GPDMA_PERIPH_1, UT_GPDMA_CH_LINEAR, GPDMA_NULL_PTR ) );
}


/**
 * \brief   Channel configuration setters write the right registers.
 *
 * \details Sets source address, block size, source increment and request source
 *          USART1 TX of channel 6.
 *
 * \par Expected results
 * - CSAR = source address, CBR1.BNDT = 16, CTR1.SINC set, CTR2.REQSEL = USART1 TX.
 * - Other channel (7) is not written.
 */
void Ut_Gpdma_ChannelConfig_WritesRegisters( void )
{
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_SourceAddr( GPDMA_PERIPH_1, UT_GPDMA_CH_2D, UT_GPDMA_SRC_ADDR ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_BlockSize( GPDMA_PERIPH_1, UT_GPDMA_CH_2D, UT_GPDMA_BLOCK_SIZE ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_SourceAddrMode( GPDMA_PERIPH_1, UT_GPDMA_CH_2D, GPDMA_ADDR_INCREMENT ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_RequestSource( GPDMA_PERIPH_1, UT_GPDMA_CH_2D, GPDMA_REQ_USART1_TX ) );

    TEST_ASSERT_EQUAL_HEX32( UT_GPDMA_SRC_ADDR,   UT_GPDMA1_CH( UT_GPDMA_CH_2D )->CSAR );
    TEST_ASSERT_EQUAL_HEX32( UT_GPDMA_BLOCK_SIZE, UT_GPDMA1_CH( UT_GPDMA_CH_2D )->CBR1 & DMA_CBR1_BNDT );
    TEST_ASSERT_BITS_HIGH( DMA_CTR1_SINC,         UT_GPDMA1_CH( UT_GPDMA_CH_2D )->CTR1 );
    TEST_ASSERT_EQUAL_HEX32( LL_GPDMA1_REQUEST_USART1_TX, UT_GPDMA1_CH( UT_GPDMA_CH_2D )->CTR2 & DMA_CTR2_REQSEL );

    /* Other channels are not touched */
    TEST_ASSERT_EQUAL_HEX32( 0u, UT_GPDMA1_CH( GPDMA_CHANNEL_7 )->CSAR );
}


/**
 * \brief   Channel configuration is rejected while transfer is in progress.
 *
 * \details Presets CCR.EN of channel 6 and sets priority.
 *
 * \par Expected results
 * - GPDMA_REQUEST_ERROR is returned, CCR keeps only EN.
 */
void Ut_Gpdma_ChannelConfig_ChannelActive_RejectedWithoutWrite( void )
{
    UT_GPDMA1_CH( UT_GPDMA_CH_2D )->CCR = DMA_CCR_EN;   /* Transfer in progress */

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_Priority( GPDMA_PERIPH_1, UT_GPDMA_CH_2D, GPDMA_PRIORITY_VERYHIGH ) );

    TEST_ASSERT_EQUAL_HEX32( DMA_CCR_EN, UT_GPDMA1_CH( UT_GPDMA_CH_2D )->CCR );
}

/* ============================== INTERRUPTS ================================ */

/**
 * \brief   Interrupt enable functions control channel interrupt bits.
 *
 * \details Enables all interrupts of channel 4 (TC, HT, DTE, USE, ULE, TO, SUSP),
 *          then disables transfer complete interrupt.
 *
 * \par Expected results
 * - CCR contains exactly all 7 interrupt enable bits.
 * - After disable: TCIE cleared, HTIE stays set.
 */
void Ut_Gpdma_IrqActiveInactive_TogglesEnableBits( void )
{
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_TransferCompleteIrqActive  ( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_HalfTransferIrqActive      ( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_TransferErrorIrqActive     ( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_ConfigErrorIrqActive       ( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_ConfigUpdateErrorIrqActive ( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_TriggerOverrunIrqActive    ( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_SuspensionIrqActive        ( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );

    TEST_ASSERT_EQUAL_HEX32( DMA_CCR_TCIE | DMA_CCR_HTIE | DMA_CCR_DTEIE | DMA_CCR_USEIE |
                             DMA_CCR_ULEIE | DMA_CCR_TOIE | DMA_CCR_SUSPIE,
                             UT_GPDMA1_CH( GPDMA_CHANNEL_4 )->CCR );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_TransferCompleteIrqInactive( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_BITS_LOW( DMA_CCR_TCIE, UT_GPDMA1_CH( GPDMA_CHANNEL_4 )->CCR );
    TEST_ASSERT_BITS_HIGH( DMA_CCR_HTIE, UT_GPDMA1_CH( GPDMA_CHANNEL_4 )->CCR );
}


/**
 * \brief   Callback setters and getters are consistent.
 *
 * \details Sets and reads back transfer complete, half transfer and error callback
 *          of channel 5, then uses invalid channel and GPDMA_NULL_PTR read pointer.
 *
 * \par Expected results
 * - Read callbacks equal the set ones.
 * - Invalid channel and GPDMA_NULL_PTR pointer: GPDMA_REQUEST_ERROR.
 */
void Ut_Gpdma_IsrHandlers_SetGet_RoundTrip( void )
{
    gpdma_IsrCallback_t  *callback    = GPDMA_NULL_PTR;
    gpdma_IsrErrCallback_t *errCallback = GPDMA_NULL_PTR;

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_TransferCompleteIsrHandler( GPDMA_PERIPH_1, GPDMA_CHANNEL_5, Ut_Gpdma_TcCallback ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_TransferCompleteIsrHandler( GPDMA_PERIPH_1, GPDMA_CHANNEL_5, &callback ) );
    TEST_ASSERT_EQUAL_PTR( Ut_Gpdma_TcCallback, callback );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_HalfTransferIsrHandler( GPDMA_PERIPH_1, GPDMA_CHANNEL_5, Ut_Gpdma_HtCallback ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_HalfTransferIsrHandler( GPDMA_PERIPH_1, GPDMA_CHANNEL_5, &callback ) );
    TEST_ASSERT_EQUAL_PTR( Ut_Gpdma_HtCallback, callback );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_ErrorIsrHandler( GPDMA_PERIPH_1, GPDMA_CHANNEL_5, Ut_Gpdma_ErrCallback ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_ErrorIsrHandler( GPDMA_PERIPH_1, GPDMA_CHANNEL_5, &errCallback ) );
    TEST_ASSERT_EQUAL_PTR( Ut_Gpdma_ErrCallback, errCallback );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_TransferCompleteIsrHandler( GPDMA_PERIPH_1, GPDMA_CHANNEL_CNT, Ut_Gpdma_TcCallback ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Get_TransferCompleteIsrHandler( GPDMA_PERIPH_1, GPDMA_CHANNEL_5, GPDMA_NULL_PTR ) );
}

/* =========================== TRANSFER LIST ================================ */

/**
 * \brief   Gpdma_Set_XferList_SrcDataSize() / Gpdma_Get_XferList_SrcDataSize() round trip.
 *
 * \details Writes source data size 16 bit to a transfer list node in emulated SRAM
 *          by the setter and reads it back by the getter. Done for channel type
 *          GPDMA_CHANNEL_LINEAR and GPDMA_CHANNEL_LINEAR_2D.
 *
 * \par Expected results
 * - Setter and getter return GPDMA_REQUEST_OK, read value equals written value.
 */
void Ut_Gpdma_XferList_SrcDataSize_RoundTrip( void )
{
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR,    Gpdma_Set_XferList_SrcDataSize, Gpdma_Get_XferList_SrcDataSize, gpdma_DataSize_t, GPDMA_DATA_SIZE_16BITS );
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR_2D, Gpdma_Set_XferList_SrcDataSize, Gpdma_Get_XferList_SrcDataSize, gpdma_DataSize_t, GPDMA_DATA_SIZE_16BITS );
}


/**
 * \brief   Gpdma_Set_XferList_DestDataSize() / Gpdma_Get_XferList_DestDataSize() round trip.
 *
 * \details Writes destination data size 32 bit to a transfer list node in emulated SRAM
 *          by the setter and reads it back by the getter. Done for channel type
 *          GPDMA_CHANNEL_LINEAR and GPDMA_CHANNEL_LINEAR_2D.
 *
 * \par Expected results
 * - Setter and getter return GPDMA_REQUEST_OK, read value equals written value.
 */
void Ut_Gpdma_XferList_DestDataSize_RoundTrip( void )
{
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR,    Gpdma_Set_XferList_DestDataSize, Gpdma_Get_XferList_DestDataSize, gpdma_DataSize_t, GPDMA_DATA_SIZE_32BITS );
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR_2D, Gpdma_Set_XferList_DestDataSize, Gpdma_Get_XferList_DestDataSize, gpdma_DataSize_t, GPDMA_DATA_SIZE_32BITS );
}


/**
 * \brief   Gpdma_Set_XferList_SrcDataOp() / Gpdma_Get_XferList_SrcDataOp() round trip.
 *
 * \details Writes source data operation byte swap to a transfer list node in emulated SRAM
 *          by the setter and reads it back by the getter. Done for channel type
 *          GPDMA_CHANNEL_LINEAR and GPDMA_CHANNEL_LINEAR_2D.
 *
 * \par Expected results
 * - Setter and getter return GPDMA_REQUEST_OK, read value equals written value.
 */
void Ut_Gpdma_XferList_SrcDataOp_RoundTrip( void )
{
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR,    Gpdma_Set_XferList_SrcDataOp, Gpdma_Get_XferList_SrcDataOp, gpdma_SrcDataOp_t, GPDMA_SRC_DATA_BYTE_SWAP );
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR_2D, Gpdma_Set_XferList_SrcDataOp, Gpdma_Get_XferList_SrcDataOp, gpdma_SrcDataOp_t, GPDMA_SRC_DATA_BYTE_SWAP );
}


/**
 * \brief   Gpdma_Set_XferList_DestDataOp() / Gpdma_Get_XferList_DestDataOp() round trip.
 *
 * \details Writes destination data operation byte swap to a transfer list node in emulated SRAM
 *          by the setter and reads it back by the getter. Done for channel type
 *          GPDMA_CHANNEL_LINEAR and GPDMA_CHANNEL_LINEAR_2D.
 *
 * \par Expected results
 * - Setter and getter return GPDMA_REQUEST_OK, read value equals written value.
 */
void Ut_Gpdma_XferList_DestDataOp_RoundTrip( void )
{
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR,    Gpdma_Set_XferList_DestDataOp, Gpdma_Get_XferList_DestDataOp, gpdma_DestDataOp_t, GPDMA_DEST_DATA_BYTE_SWAP );
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR,    Gpdma_Set_XferList_DestDataOp, Gpdma_Get_XferList_DestDataOp, gpdma_DestDataOp_t, GPDMA_DEST_DATA_BYTE_2BYTES_SWAP );
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR_2D, Gpdma_Set_XferList_DestDataOp, Gpdma_Get_XferList_DestDataOp, gpdma_DestDataOp_t, GPDMA_DEST_DATA_BYTE_SWAP );
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR_2D, Gpdma_Set_XferList_DestDataOp, Gpdma_Get_XferList_DestDataOp, gpdma_DestDataOp_t, GPDMA_DEST_DATA_BYTE_2BYTES_SWAP );
}


/**
 * \brief   Gpdma_Set_XferList_SrcAddrMode() / Gpdma_Get_XferList_SrcAddrMode() round trip.
 *
 * \details Writes source address mode increment to a transfer list node in emulated SRAM
 *          by the setter and reads it back by the getter. Done for channel type
 *          GPDMA_CHANNEL_LINEAR and GPDMA_CHANNEL_LINEAR_2D.
 *
 * \par Expected results
 * - Setter and getter return GPDMA_REQUEST_OK, read value equals written value.
 */
void Ut_Gpdma_XferList_SrcAddrMode_RoundTrip( void )
{
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR,    Gpdma_Set_XferList_SrcAddrMode, Gpdma_Get_XferList_SrcAddrMode, gpdma_AddrMode_t, GPDMA_ADDR_INCREMENT );
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR_2D, Gpdma_Set_XferList_SrcAddrMode, Gpdma_Get_XferList_SrcAddrMode, gpdma_AddrMode_t, GPDMA_ADDR_INCREMENT );
}


/**
 * \brief   Gpdma_Set_XferList_DestAddrMode() / Gpdma_Get_XferList_DestAddrMode() round trip.
 *
 * \details Writes destination address mode increment to a transfer list node in emulated SRAM
 *          by the setter and reads it back by the getter. Done for channel type
 *          GPDMA_CHANNEL_LINEAR and GPDMA_CHANNEL_LINEAR_2D.
 *
 * \par Expected results
 * - Setter and getter return GPDMA_REQUEST_OK, read value equals written value.
 */
void Ut_Gpdma_XferList_DestAddrMode_RoundTrip( void )
{
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR,    Gpdma_Set_XferList_DestAddrMode, Gpdma_Get_XferList_DestAddrMode, gpdma_AddrMode_t, GPDMA_ADDR_INCREMENT );
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR_2D, Gpdma_Set_XferList_DestAddrMode, Gpdma_Get_XferList_DestAddrMode, gpdma_AddrMode_t, GPDMA_ADDR_INCREMENT );
}


/**
 * \brief   Gpdma_Set_XferList_TriggerType() / Gpdma_Get_XferList_TriggerType() round trip.
 *
 * \details Writes trigger type rising edge to a transfer list node in emulated SRAM
 *          by the setter and reads it back by the getter. Done for channel type
 *          GPDMA_CHANNEL_LINEAR and GPDMA_CHANNEL_LINEAR_2D.
 *
 * \par Expected results
 * - Setter and getter return GPDMA_REQUEST_OK, read value equals written value.
 */
void Ut_Gpdma_XferList_TriggerType_RoundTrip( void )
{
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR,    Gpdma_Set_XferList_TriggerType, Gpdma_Get_XferList_TriggerType, gpdma_TrgType_t, GPDMA_TRG_RISING );
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR_2D, Gpdma_Set_XferList_TriggerType, Gpdma_Get_XferList_TriggerType, gpdma_TrgType_t, GPDMA_TRG_RISING );
}


/**
 * \brief   Gpdma_Set_XferList_TriggerSrc() / Gpdma_Get_XferList_TriggerSrc() round trip.
 *
 * \details Writes trigger source TIM5 TRGO to a transfer list node in emulated SRAM
 *          by the setter and reads it back by the getter. Done for channel type
 *          GPDMA_CHANNEL_LINEAR and GPDMA_CHANNEL_LINEAR_2D.
 *
 * \par Expected results
 * - Setter and getter return GPDMA_REQUEST_OK, read value equals written value.
 */
void Ut_Gpdma_XferList_TriggerSrc_RoundTrip( void )
{
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR,    Gpdma_Set_XferList_TriggerSrc, Gpdma_Get_XferList_TriggerSrc, gpdma_TrgSrcId_t, GPDMA_TRG_TIM5_TRGO );
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR_2D, Gpdma_Set_XferList_TriggerSrc, Gpdma_Get_XferList_TriggerSrc, gpdma_TrgSrcId_t, GPDMA_TRG_TIM5_TRGO );
}


/**
 * \brief   Gpdma_Set_XferList_TriggerMode() / Gpdma_Get_XferList_TriggerMode() round trip.
 *
 * \details Writes trigger mode 2D block to a transfer list node in emulated SRAM
 *          by the setter and reads it back by the getter. Done for channel type
 *          GPDMA_CHANNEL_LINEAR and GPDMA_CHANNEL_LINEAR_2D.
 *
 * \par Expected results
 * - Setter and getter return GPDMA_REQUEST_OK, read value equals written value.
 */
void Ut_Gpdma_XferList_TriggerMode_RoundTrip( void )
{
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR,    Gpdma_Set_XferList_TriggerMode, Gpdma_Get_XferList_TriggerMode, gpdma_TriggerMode_t, GPDMA_TRIGGER_2D_BLOCK );
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR_2D, Gpdma_Set_XferList_TriggerMode, Gpdma_Get_XferList_TriggerMode, gpdma_TriggerMode_t, GPDMA_TRIGGER_2D_BLOCK );
}


/**
 * \brief   Gpdma_Set_XferList_RequestMode() / Gpdma_Get_XferList_RequestMode() round trip.
 *
 * \details Writes request mode block to a transfer list node in emulated SRAM
 *          by the setter and reads it back by the getter. Done for channel type
 *          GPDMA_CHANNEL_LINEAR and GPDMA_CHANNEL_LINEAR_2D.
 *
 * \par Expected results
 * - Setter and getter return GPDMA_REQUEST_OK, read value equals written value.
 */
void Ut_Gpdma_XferList_RequestMode_RoundTrip( void )
{
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR,    Gpdma_Set_XferList_RequestMode, Gpdma_Get_XferList_RequestMode, gpdma_PeriphReqMode_t, GPDMA_PERIPH_REQ_BLOCK );
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR_2D, Gpdma_Set_XferList_RequestMode, Gpdma_Get_XferList_RequestMode, gpdma_PeriphReqMode_t, GPDMA_PERIPH_REQ_BLOCK );
}


/**
 * \brief   Gpdma_Set_XferList_RequestSrc() / Gpdma_Get_XferList_RequestSrc() round trip.
 *
 * \details Writes request source SPI1 RX to a transfer list node in emulated SRAM
 *          by the setter and reads it back by the getter. Done for channel type
 *          GPDMA_CHANNEL_LINEAR and GPDMA_CHANNEL_LINEAR_2D.
 *
 * \par Expected results
 * - Setter and getter return GPDMA_REQUEST_OK, read value equals written value.
 */
void Ut_Gpdma_XferList_RequestSrc_RoundTrip( void )
{
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR,    Gpdma_Set_XferList_RequestSrc, Gpdma_Get_XferList_RequestSrc, gpdma_PeriphReqId_t, GPDMA_REQ_SPI1_RX );
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR_2D, Gpdma_Set_XferList_RequestSrc, Gpdma_Get_XferList_RequestSrc, gpdma_PeriphReqId_t, GPDMA_REQ_SPI1_RX );
}


/**
 * \brief   Gpdma_Set_XferList_BlockSize() / Gpdma_Get_XferList_BlockSize() round trip.
 *
 * \details Writes block size 16 bytes to a transfer list node in emulated SRAM
 *          by the setter and reads it back by the getter. Done for channel type
 *          GPDMA_CHANNEL_LINEAR and GPDMA_CHANNEL_LINEAR_2D.
 *
 * \par Expected results
 * - Setter and getter return GPDMA_REQUEST_OK, read value equals written value.
 */
void Ut_Gpdma_XferList_BlockSize_RoundTrip( void )
{
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR,    Gpdma_Set_XferList_BlockSize, Gpdma_Get_XferList_BlockSize, gpdma_BlockSize_t, UT_GPDMA_BLOCK_SIZE );
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR_2D, Gpdma_Set_XferList_BlockSize, Gpdma_Get_XferList_BlockSize, gpdma_BlockSize_t, UT_GPDMA_BLOCK_SIZE );
}


/**
 * \brief   Gpdma_Set_XferList_BlockRepeatCnt() / Gpdma_Get_XferList_BlockRepeatCnt() round trip.
 *
 * \details Writes block repeat count 5 to a transfer list node in emulated SRAM
 *          by the setter and reads it back by the getter. Done for channel type
 *          GPDMA_CHANNEL_LINEAR and GPDMA_CHANNEL_LINEAR_2D.
 *
 * \par Expected results
 * - Setter and getter return GPDMA_REQUEST_OK.
 * - GPDMA_CHANNEL_LINEAR: read value 0 (block repeat count used only by 2D channel).
 * - GPDMA_CHANNEL_LINEAR_2D: read value equals written value.
 * - Maximal value 0x7FF (11-bit BRC field) is accepted, 0x800 returns GPDMA_REQUEST_ERROR.
 */
void Ut_Gpdma_XferList_BlockRepeatCnt_RoundTrip( void )
{
    volatile gpdma_XferList_t * const node = REGMEM_SRAM_PTR( volatile gpdma_XferList_t, UT_GPDMA_LIST_OFFSET_A );
    gpdma_BlockRep_t                  readValue = 0xFFu;

    /* Block repeat count is not used by linear channel - field is written 0 */
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_XferList_BlockRepeatCnt( node, GPDMA_CHANNEL_LINEAR, 5u ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_XferList_BlockRepeatCnt( node, GPDMA_CHANNEL_LINEAR, &readValue ) );
    TEST_ASSERT_EQUAL_UINT32( 0u, readValue );

    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR_2D, Gpdma_Set_XferList_BlockRepeatCnt, Gpdma_Get_XferList_BlockRepeatCnt, gpdma_BlockRep_t, 5u );
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR_2D, Gpdma_Set_XferList_BlockRepeatCnt, Gpdma_Get_XferList_BlockRepeatCnt, gpdma_BlockRep_t, 0x7FFu );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_XferList_BlockRepeatCnt( node, GPDMA_CHANNEL_LINEAR_2D, 0x800u ) );
}


/**
 * \brief   Gpdma_Set_XferList_SrcAddr() / Gpdma_Get_XferList_SrcAddr() round trip.
 *
 * \details Writes source address (emulated SRAM) to a transfer list node in emulated SRAM
 *          by the setter and reads it back by the getter. Done for channel type
 *          GPDMA_CHANNEL_LINEAR and GPDMA_CHANNEL_LINEAR_2D.
 *
 * \par Expected results
 * - Setter and getter return GPDMA_REQUEST_OK, read value equals written value.
 */
void Ut_Gpdma_XferList_SrcAddr_RoundTrip( void )
{
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR,    Gpdma_Set_XferList_SrcAddr, Gpdma_Get_XferList_SrcAddr, gpdma_SrcAddr_t, UT_GPDMA_SRC_ADDR );
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR_2D, Gpdma_Set_XferList_SrcAddr, Gpdma_Get_XferList_SrcAddr, gpdma_SrcAddr_t, UT_GPDMA_SRC_ADDR );
}


/**
 * \brief   Gpdma_Set_XferList_DestAddr() / Gpdma_Get_XferList_DestAddr() round trip.
 *
 * \details Writes destination address (source + 0x40) to a transfer list node in emulated SRAM
 *          by the setter and reads it back by the getter. Done for channel type
 *          GPDMA_CHANNEL_LINEAR and GPDMA_CHANNEL_LINEAR_2D.
 *
 * \par Expected results
 * - Setter and getter return GPDMA_REQUEST_OK, read value equals written value.
 */
void Ut_Gpdma_XferList_DestAddr_RoundTrip( void )
{
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR,    Gpdma_Set_XferList_DestAddr, Gpdma_Get_XferList_DestAddr, gpdma_DstAddr_t, ( UT_GPDMA_SRC_ADDR + 0x40u ) );
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR_2D, Gpdma_Set_XferList_DestAddr, Gpdma_Get_XferList_DestAddr, gpdma_DstAddr_t, ( UT_GPDMA_SRC_ADDR + 0x40u ) );
}


/**
 * \brief   Gpdma_Set_XferList_NextXferAddr() / Gpdma_Get_XferList_NextXferAddr() round trip.
 *
 * \details Writes address of the next node to a transfer list node in emulated SRAM
 *          by the setter and reads it back by the getter. Done for channel type
 *          GPDMA_CHANNEL_LINEAR and GPDMA_CHANNEL_LINEAR_2D.
 *
 * \par Expected results
 * - Setter and getter return GPDMA_REQUEST_OK, read value equals written value.
 */
void Ut_Gpdma_XferList_NextXferAddr_RoundTrip( void )
{
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR,    Gpdma_Set_XferList_NextXferAddr, Gpdma_Get_XferList_NextXferAddr, gpdma_DataAddr_t, ( REGMEM_SRAM_BASE + UT_GPDMA_LIST_OFFSET_A + 0x20u ) );
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR_2D, Gpdma_Set_XferList_NextXferAddr, Gpdma_Get_XferList_NextXferAddr, gpdma_DataAddr_t, ( REGMEM_SRAM_BASE + UT_GPDMA_LIST_OFFSET_A + 0x20u ) );
}


/**
 * \brief   Transfer list node functions reject invalid arguments.
 *
 * \details Calls source data size setter / getter with GPDMA_NULL_PTR node, invalid data
 *          size and GPDMA_NULL_PTR read pointer.
 *
 * \par Expected results
 * - GPDMA_REQUEST_ERROR is returned in all cases.
 */
void Ut_Gpdma_XferList_InvalidArgs_ReturnError( void )
{
    volatile gpdma_XferList_t * const node = REGMEM_SRAM_PTR( volatile gpdma_XferList_t, UT_GPDMA_LIST_OFFSET_A );
    gpdma_DataSize_t dataSize = GPDMA_DATA_SIZE_8BITS;

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_XferList_SrcDataSize( GPDMA_NULL_PTR, GPDMA_CHANNEL_LINEAR,     GPDMA_DATA_SIZE_8BITS ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_XferList_SrcDataSize( node, GPDMA_CHANNEL_LINEAR,     GPDMA_DATA_SIZE_CNT ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Get_XferList_SrcDataSize( node, GPDMA_CHANNEL_LINEAR,     GPDMA_NULL_PTR ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Get_XferList_SrcDataSize( GPDMA_NULL_PTR, GPDMA_CHANNEL_LINEAR,     &dataSize ) );
}


/**
 * \brief   Burst length of transfer list node - round trip.
 *
 * \details Writes source burst length 8 and destination burst length 2 to a node
 *          in emulated SRAM and reads them back.
 * \note    Bug AB#730: getters masked the node register by the bit position and
 *          did not shift - wrong burst length was returned.
 *
 * \par Expected results
 * - Read burst lengths equal written ones.
 */
void Ut_Gpdma_XferList_BurstLength_SetGet_RoundTrip( void )
{
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR_2D, Gpdma_Set_XferList_SrcBurstLen,  Gpdma_Get_XferList_SrcBurstLen,  gpdma_BurstLength_t, 8u );
    UT_GPDMA_LIST_ROUNDTRIP( GPDMA_CHANNEL_LINEAR_2D, Gpdma_Set_XferList_DestBurstLen, Gpdma_Get_XferList_DestBurstLen, gpdma_BurstLength_t, 2u );
}


/**
 * \brief   Transfer complete event mode of transfer list node - round trip.
 *
 * \details For every transfer event mode writes it to a node and reads it back,
 *          checks CTR2.TCEM of the linear node layout.
 * \note    Bug AB#731: setter and getter used inverted conditions - wrong TCEM was
 *          written by Gpdma_Init() for every transfer.
 *
 * \par Expected results
 * - Read event mode equals written one, TCEM holds the LL value of the event.
 * - Invalid event mode and GPDMA_NULL_PTR output: GPDMA_REQUEST_ERROR.
 */
void Ut_Gpdma_XferList_XferCpltEvent_WritesTcemAndRoundTrips( void )
{
    volatile gpdma_XferList_t * const node = REGMEM_SRAM_PTR( volatile gpdma_XferList_t, UT_GPDMA_LIST_OFFSET_A );
    const uint32_t tcemValues[ GPDMA_TRANSFER_EVENT_CNT ] = { LL_DMA_TCEM_BLK_TRANSFER,         LL_DMA_TCEM_RPT_BLK_TRANSFER,
                                                              LL_DMA_TCEM_EACH_LLITEM_TRANSFER, LL_DMA_TCEM_LAST_LLITEM_TRANSFER };

    for( uint32_t eventId = 0u; GPDMA_TRANSFER_EVENT_CNT > eventId; eventId++ )
    {
        gpdma_TransferEvent_t readEvent = GPDMA_TRANSFER_EVENT_CNT;

        TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_XferList_XferCpltEvent( node, GPDMA_CHANNEL_LINEAR_2D, (gpdma_TransferEvent_t)eventId ) );
        TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_XferList_XferCpltEvent( node, GPDMA_CHANNEL_LINEAR_2D, &readEvent ) );
        TEST_ASSERT_EQUAL( eventId, readEvent );

        TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_XferList_XferCpltEvent( node, GPDMA_CHANNEL_LINEAR, (gpdma_TransferEvent_t)eventId ) );
        TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_XferList_XferCpltEvent( node, GPDMA_CHANNEL_LINEAR, &readEvent ) );
        TEST_ASSERT_EQUAL( eventId, readEvent );
        TEST_ASSERT_EQUAL_HEX32( tcemValues[ eventId ], node->Register[ 1u ] & DMA_CTR2_TCEM );   /* Linear node: CTR1, CTR2, ... */
    }

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_XferList_XferCpltEvent( node, GPDMA_CHANNEL_LINEAR, GPDMA_TRANSFER_EVENT_CNT ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Get_XferList_XferCpltEvent( node, GPDMA_CHANNEL_LINEAR, GPDMA_NULL_PTR ) );
}


/**
 * \brief   Transfer list functions reject invalid channel type.
 *
 * \details Sets and reads source data size and transfer complete event mode of a
 *          node with channel type GPDMA_CHANNEL_OPTION_CNT.
 * \note    Bug AB#732: invalid channel type was handled as linear channel.
 *
 * \par Expected results
 * - GPDMA_REQUEST_ERROR for setters and getters, node registers not written.
 */
void Ut_Gpdma_XferList_InvalidChannelType_ReturnsError( void )
{
    volatile gpdma_XferList_t * const node = REGMEM_SRAM_PTR( volatile gpdma_XferList_t, UT_GPDMA_LIST_OFFSET_A );
    gpdma_DataSize_t      dataSize = GPDMA_DATA_SIZE_8BITS;
    gpdma_TransferEvent_t eventId  = GPDMA_TRANSFER_EVENT_BLOCK;

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_XferList_SrcDataSize( node, GPDMA_CHANNEL_OPTION_CNT, GPDMA_DATA_SIZE_32BITS ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Get_XferList_SrcDataSize( node, GPDMA_CHANNEL_OPTION_CNT, &dataSize ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_XferList_XferCpltEvent( node, GPDMA_CHANNEL_OPTION_CNT, GPDMA_TRANSFER_EVENT_LAST_TRANSFER ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Get_XferList_XferCpltEvent( node, GPDMA_CHANNEL_OPTION_CNT, &eventId ) );

    for( uint32_t regId = 0u; ( sizeof( node->Register ) / sizeof( node->Register[ 0 ] ) ) > regId; regId++ )
    {
        TEST_ASSERT_EQUAL_HEX32( 0u, node->Register[ regId ] );
    }
}

/* ============================ INITIALIZATION ============================== */

/**
 * \brief   Gpdma_Init() configures channel for single memory to USART1 transfer.
 *
 * \details Initializes channel 2 with one transfer (memory -> USART1 TDR, 16 bytes,
 *          source increment), list in emulated SRAM. GPDMA1 clock is inactive -
 *          activation in RCC is expected. ISR is captured by NVIC stub.
 *
 * \par Expected results
 * - GPDMA_REQUEST_OK.
 * - CSAR = source buffer, CDAR = USART1 TDR, CBR1.BNDT = 16, REQSEL = USART1 TX,
 *   DREQ set (destination request), SINC set.
 * - CLBAR = upper half of list address.
 * - TCIE and DTEIE set, channel not enabled (started by application).
 * - Channel ISR registered in NVIC.
 */
void Ut_Gpdma_Init_SingleTransfer_ConfiguresChannel( void )
{
    gpdma_ConfigStruct_t config;

    Ut_Gpdma_Get_Config( &config, UT_GPDMA_CH_LINEAR, UT_GPDMA_LIST_OFFSET_A );
    Ut_Gpdma_Expect_ClockActivation( RCC_FUNCTION_INACTIVE );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Init( &config ) );

    TEST_ASSERT_EQUAL_HEX32( UT_GPDMA_SRC_ADDR,                        UT_GPDMA1_CH( UT_GPDMA_CH_LINEAR )->CSAR );
    TEST_ASSERT_EQUAL_HEX32( (uint32_t)(uintptr_t)&USART1->TDR,         UT_GPDMA1_CH( UT_GPDMA_CH_LINEAR )->CDAR );
    TEST_ASSERT_EQUAL_HEX32( UT_GPDMA_BLOCK_SIZE,                      UT_GPDMA1_CH( UT_GPDMA_CH_LINEAR )->CBR1 & DMA_CBR1_BNDT );
    TEST_ASSERT_EQUAL_HEX32( LL_GPDMA1_REQUEST_USART1_TX,              UT_GPDMA1_CH( UT_GPDMA_CH_LINEAR )->CTR2 & DMA_CTR2_REQSEL );
    TEST_ASSERT_BITS_HIGH( DMA_CTR2_DREQ,                              UT_GPDMA1_CH( UT_GPDMA_CH_LINEAR )->CTR2 );   /* Destination (peripheral) request */
    TEST_ASSERT_BITS_HIGH( DMA_CTR1_SINC,                              UT_GPDMA1_CH( UT_GPDMA_CH_LINEAR )->CTR1 );
    TEST_ASSERT_EQUAL_HEX32( REGMEM_SRAM_BASE & UT_GPDMA_UPPER_HALF_MASK, UT_GPDMA1_CH( UT_GPDMA_CH_LINEAR )->CLBAR & DMA_CLBAR_LBA );
    TEST_ASSERT_BITS_HIGH( DMA_CCR_TCIE | DMA_CCR_DTEIE,               UT_GPDMA1_CH( UT_GPDMA_CH_LINEAR )->CCR );
    TEST_ASSERT_BITS_LOW( DMA_CCR_EN,                                  UT_GPDMA1_CH( UT_GPDMA_CH_LINEAR )->CCR );    /* Started by application */
    TEST_ASSERT_NOT_NULL( utGpdma_ChannelIsr );
}


/**
 * \brief   Gpdma_Init() rejects invalid configuration.
 *
 * \details Calls Gpdma_Init() with GPDMA_NULL_PTR configuration, without transfer list and
 *          with invalid channel.
 *
 * \par Expected results
 * - GPDMA_REQUEST_ERROR is returned in all cases, RCC and NVIC are not called.
 */
void Ut_Gpdma_Init_InvalidConfig_ReturnsErrorWithoutAccess( void )
{
    gpdma_ConfigStruct_t config;

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Init( GPDMA_NULL_PTR ) );

    Ut_Gpdma_Get_Config( &config, UT_GPDMA_CH_LINEAR, UT_GPDMA_LIST_OFFSET_A );
    config.XferList = GPDMA_NULL_PTR;
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Init( &config ) );

    Ut_Gpdma_Get_Config( &config, UT_GPDMA_CH_LINEAR, UT_GPDMA_LIST_OFFSET_A );
    config.ChannelId = GPDMA_CHANNEL_CNT;
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Init( &config ) );
}


/**
 * \brief   Gpdma_Init() is rejected for channel with transfer in progress.
 *
 * \details Presets CCR.EN of channel 2 (clock already active) and initializes it.
 *
 * \par Expected results
 * - GPDMA_REQUEST_ERROR, CSAR is not written.
 */
void Ut_Gpdma_Init_ChannelActive_ReturnsError( void )
{
    gpdma_ConfigStruct_t config;

    Ut_Gpdma_Get_Config( &config, UT_GPDMA_CH_LINEAR, UT_GPDMA_LIST_OFFSET_A );
    UT_GPDMA1_CH( UT_GPDMA_CH_LINEAR )->CCR = DMA_CCR_EN;

    Ut_Gpdma_Expect_ClockActivation( RCC_FUNCTION_ACTIVE );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Init( &config ) );
    TEST_ASSERT_EQUAL_HEX32( 0u, UT_GPDMA1_CH( UT_GPDMA_CH_LINEAR )->CSAR );
}


/**
 * \brief   Gpdma_Init() with single list access mode refuses second initialization.
 *
 * \details Initializes channel 2 with GPDMA_TRANSFER_LIST_ACCESS_SINGLE twice.
 *
 * \par Expected results
 * - First call GPDMA_REQUEST_OK, second call GPDMA_REQUEST_ERROR (channel already
 *   owns a transfer list).
 */
void Ut_Gpdma_Init_SecondSingleAccess_ReturnsError( void )
{
    gpdma_ConfigStruct_t config;

    Ut_Gpdma_Get_Config( &config, UT_GPDMA_CH_LINEAR, UT_GPDMA_LIST_OFFSET_A );
    config.XferListAccessMode = GPDMA_TRANSFER_LIST_ACCESS_SINGLE;
    Ut_Gpdma_Expect_ClockActivation( RCC_FUNCTION_INACTIVE );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Init( &config ) );

    /* Channel already owns a transfer list */
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Init( &config ) );
}

/* ========================= INTERRUPT HANDLING ============================= */

/**
 * \brief   Channel ISR handles transfer complete and half transfer.
 *
 * \details Initializes channel 2 with TC and HT callbacks, presets CSR TCF and HTF
 *          and calls captured ISR.
 *
 * \par Expected results
 * - TC and HT callbacks called once, error callback not called.
 * - CFCR is written per flag in event order (HT before TC) - emulated register
 *   keeps the last one (TCF).
 */
void Ut_Gpdma_Isr_TransferCompleteAndHalf_CallsCallbacksAndClearsFlags( void )
{
    gpdma_ConfigStruct_t config;

    Ut_Gpdma_Get_Config( &config, UT_GPDMA_CH_LINEAR, UT_GPDMA_LIST_OFFSET_A );
    config.HalfTransferIsr = Ut_Gpdma_HtCallback;
    Ut_Gpdma_Expect_ClockActivation( RCC_FUNCTION_INACTIVE );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Init( &config ) );

    UT_GPDMA1_CH( UT_GPDMA_CH_LINEAR )->CSR = DMA_CSR_TCF | DMA_CSR_HTF;

    utGpdma_ChannelIsr();

    TEST_ASSERT_EQUAL_UINT32( 1u, utGpdma_TcCnt );
    TEST_ASSERT_EQUAL_UINT32( 1u, utGpdma_HtCnt );
    TEST_ASSERT_EQUAL_UINT32( 0u, utGpdma_ErrCnt );

    /* CFCR is written per flag (WRITE_REG), HT before TC - emulated register keeps the last one */
    TEST_ASSERT_EQUAL_HEX32( DMA_CFCR_TCF, UT_GPDMA1_CH( UT_GPDMA_CH_LINEAR )->CFCR );
}


/**
 * \brief   Channel ISR reports transfer error.
 *
 * \details Initializes channel 2 with error mask GPDMA_ERROR_TRANSFER, presets CSR
 *          DTEF and calls captured ISR.
 *
 * \par Expected results
 * - TC callback not called, error callback once with GPDMA_ERROR_TRANSFER.
 * - DTEF is cleared (CFCR.DTEF written).
 */
void Ut_Gpdma_Isr_TransferError_CallsErrorCallback( void )
{
    gpdma_ConfigStruct_t config;

    Ut_Gpdma_Get_Config( &config, UT_GPDMA_CH_LINEAR, UT_GPDMA_LIST_OFFSET_A );
    Ut_Gpdma_Expect_ClockActivation( RCC_FUNCTION_INACTIVE );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Init( &config ) );

    UT_GPDMA1_CH( UT_GPDMA_CH_LINEAR )->CSR = DMA_CSR_DTEF;

    utGpdma_ChannelIsr();

    TEST_ASSERT_EQUAL_UINT32( 0u, utGpdma_TcCnt );
    TEST_ASSERT_EQUAL_UINT32( 1u, utGpdma_ErrCnt );
    TEST_ASSERT_EQUAL( GPDMA_ERROR_TRANSFER, utGpdma_LastError );
    TEST_ASSERT_BITS_HIGH( DMA_CFCR_DTEF, UT_GPDMA1_CH( UT_GPDMA_CH_LINEAR )->CFCR );
}


/**
 * \brief   Channel ISR ignores flags of disabled interrupt sources.
 *
 * \details Initializes channel 2 with TC callback and error mask GPDMA_ERROR_TRANSFER
 *          (SUSPIE, HTIE disabled), presets CSR SUSPF and HTF and calls captured ISR,
 *          then presets TCF together with SUSPF.
 * \note    Bug AB#399: SUSPF set by channel deactivation (suspension before reset) was
 *          reported as GPDMA_ERROR_SUSPENDED by a pending TC interrupt - USART DMA
 *          stopped the transfer without reporting an error.
 *
 * \par Expected results
 * - SUSPF / HTF only: no callback, CFCR not written.
 * - TCF and SUSPF: TC callback once, no error callback, only TCF cleared.
 */
void Ut_Gpdma_Isr_FlagsOfDisabledIrq_Ignored( void )
{
    gpdma_ConfigStruct_t config;

    Ut_Gpdma_Get_Config( &config, UT_GPDMA_CH_LINEAR, UT_GPDMA_LIST_OFFSET_A );
    Ut_Gpdma_Expect_ClockActivation( RCC_FUNCTION_INACTIVE );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Init( &config ) );

    TEST_ASSERT_BITS_LOW( DMA_CCR_SUSPIE | DMA_CCR_HTIE, UT_GPDMA1_CH( UT_GPDMA_CH_LINEAR )->CCR );

    UT_GPDMA1_CH( UT_GPDMA_CH_LINEAR )->CSR = DMA_CSR_SUSPF | DMA_CSR_HTF;

    utGpdma_ChannelIsr();

    TEST_ASSERT_EQUAL_UINT32( 0u, utGpdma_TcCnt );
    TEST_ASSERT_EQUAL_UINT32( 0u, utGpdma_ErrCnt );
    TEST_ASSERT_EQUAL_HEX32( 0u, UT_GPDMA1_CH( UT_GPDMA_CH_LINEAR )->CFCR );

    UT_GPDMA1_CH( UT_GPDMA_CH_LINEAR )->CSR = DMA_CSR_TCF | DMA_CSR_SUSPF;

    utGpdma_ChannelIsr();

    TEST_ASSERT_EQUAL_UINT32( 1u, utGpdma_TcCnt );
    TEST_ASSERT_EQUAL_UINT32( 0u, utGpdma_ErrCnt );
    TEST_ASSERT_EQUAL_HEX32( DMA_CFCR_TCF, UT_GPDMA1_CH( UT_GPDMA_CH_LINEAR )->CFCR );
}

/**
 * \brief   Allocated ports of transfer list node - round trip.
 *
 * \details Writes source and destination port 0 and 1 to a node in emulated SRAM and
 *          reads them back. Done for channel type GPDMA_CHANNEL_LINEAR and
 *          GPDMA_CHANNEL_LINEAR_2D.
 *
 * \par Expected results
 * - Setters and getters return GPDMA_REQUEST_OK, read ports equal written ones.
 * - GPDMA_NULL_PTR node, invalid channel type and GPDMA_NULL_PTR output: GPDMA_REQUEST_ERROR.
 */
void Ut_Gpdma_XferList_Ports_RoundTrip( void )
{
    const gpdma_ChannelType_t channelTypes[ 2u ] = { GPDMA_CHANNEL_LINEAR, GPDMA_CHANNEL_LINEAR_2D };
    const gpdma_PortId_t      ports[ 2u ]        = { GPDMA_PORT_0, GPDMA_PORT_1 };
    volatile gpdma_XferList_t * const node = REGMEM_SRAM_PTR( volatile gpdma_XferList_t, UT_GPDMA_LIST_OFFSET_A );
    gpdma_PortId_t            port = GPDMA_PORT_0;

    for( uint32_t typeIdx = 0u; 2u > typeIdx; typeIdx++ )
    {
        for( uint32_t portIdx = 0u; 2u > portIdx; portIdx++ )
        {
            port = ( GPDMA_PORT_0 == ports[ portIdx ] ) ? GPDMA_PORT_1 : GPDMA_PORT_0;
            TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_XferList_SrcPort( node, channelTypes[ typeIdx ], ports[ portIdx ], GPDMA_DIR_MEMORY_TO_MEMORY ) );
            TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_XferList_SrcPort( node, channelTypes[ typeIdx ], &port ) );
            TEST_ASSERT_EQUAL( ports[ portIdx ], port );

            port = ( GPDMA_PORT_0 == ports[ portIdx ] ) ? GPDMA_PORT_1 : GPDMA_PORT_0;
            TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_XferList_DestPort( node, channelTypes[ typeIdx ], ports[ portIdx ], GPDMA_DIR_MEMORY_TO_MEMORY ) );
            TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_XferList_DestPort( node, channelTypes[ typeIdx ], &port ) );
            TEST_ASSERT_EQUAL( ports[ portIdx ], port );
        }
    }

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Get_XferList_SrcPort( GPDMA_NULL_PTR, GPDMA_CHANNEL_LINEAR, &port ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Get_XferList_SrcPort( node, GPDMA_CHANNEL_OPTION_CNT, &port ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Get_XferList_SrcPort( node, GPDMA_CHANNEL_LINEAR, GPDMA_NULL_PTR ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Get_XferList_DestPort( GPDMA_NULL_PTR, GPDMA_CHANNEL_LINEAR, &port ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Get_XferList_DestPort( node, GPDMA_CHANNEL_OPTION_CNT, &port ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Get_XferList_DestPort( node, GPDMA_CHANNEL_LINEAR, GPDMA_NULL_PTR ) );
}


/**
 * \brief   Gpdma_Set_XferList_Direction() / Gpdma_Get_XferList_Direction() round trip.
 *
 * \details Writes every transfer direction to a node in emulated SRAM and reads it
 *          back. Done for channel type GPDMA_CHANNEL_LINEAR and GPDMA_CHANNEL_LINEAR_2D.
 *
 * \par Expected results
 * - Setter and getter return GPDMA_REQUEST_OK, read direction equals written one.
 * - GPDMA_NULL_PTR node, invalid direction and GPDMA_NULL_PTR output: GPDMA_REQUEST_ERROR.
 */
void Ut_Gpdma_XferList_Direction_RoundTrip( void )
{
    const gpdma_ChannelType_t channelTypes[ 2u ] = { GPDMA_CHANNEL_LINEAR, GPDMA_CHANNEL_LINEAR_2D };
    const gpdma_Direction_t   directions[ 3u ]   = { GPDMA_DIR_PERIPH_TO_MEMORY, GPDMA_DIR_MEMORY_TO_PERIPH, GPDMA_DIR_MEMORY_TO_MEMORY };
    volatile gpdma_XferList_t * const node = REGMEM_SRAM_PTR( volatile gpdma_XferList_t, UT_GPDMA_LIST_OFFSET_A );
    gpdma_Direction_t         direction = GPDMA_DIR_PERIPH_TO_MEMORY;

    for( uint32_t typeIdx = 0u; 2u > typeIdx; typeIdx++ )
    {
        for( uint32_t dirIdx = 0u; 3u > dirIdx; dirIdx++ )
        {
            TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_XferList_Direction( node, channelTypes[ typeIdx ], directions[ dirIdx ] ) );
            TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_XferList_Direction( node, channelTypes[ typeIdx ], &direction ) );
            TEST_ASSERT_EQUAL( directions[ dirIdx ], direction );
        }
    }

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_XferList_Direction( GPDMA_NULL_PTR, GPDMA_CHANNEL_LINEAR, GPDMA_DIR_MEMORY_TO_MEMORY ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_XferList_Direction( node, GPDMA_CHANNEL_LINEAR, GPDMA_DIR_CNT ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Get_XferList_Direction( node, GPDMA_CHANNEL_LINEAR, GPDMA_NULL_PTR ) );
}


/**
 * \brief   Block offsets of 2D transfer list node - round trip.
 *
 * \details Writes source block offset 100 B / repeated block offset 200 B and destination
 *          block offset 300 B / repeated block offset 400 B to a 2D node in emulated SRAM
 *          and reads them back. A linear node ignores the offsets (not available).
 *
 * \par Expected results
 * - 2D node: setters and getters return GPDMA_REQUEST_OK, read offsets equal written ones.
 * - Linear node: GPDMA_REQUEST_OK, read offsets are 0.
 * - GPDMA_NULL_PTR node, invalid channel type, GPDMA_NULL_PTR outputs: GPDMA_REQUEST_ERROR.
 */
void Ut_Gpdma_XferList_Offset2D_RoundTrip( void )
{
    volatile gpdma_XferList_t * const node = REGMEM_SRAM_PTR( volatile gpdma_XferList_t, UT_GPDMA_LIST_OFFSET_A );
    gpdma_ByteCnt_t blockOffset    = 0xFFFFu;
    gpdma_ByteCnt_t repBlockOffset = 0xFFFFu;

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_XferList_SrcOffset2D( node, GPDMA_CHANNEL_LINEAR_2D, 100u, 200u ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_XferList_DstOffset2D( node, GPDMA_CHANNEL_LINEAR_2D, 300u, 400u ) );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_XferList_SrcOffset2D( node, GPDMA_CHANNEL_LINEAR_2D, &blockOffset, &repBlockOffset ) );
    TEST_ASSERT_EQUAL_UINT32( 100u, blockOffset );
    TEST_ASSERT_EQUAL_UINT32( 200u, repBlockOffset );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_XferList_DstOffset2D( node, GPDMA_CHANNEL_LINEAR_2D, &blockOffset, &repBlockOffset ) );
    TEST_ASSERT_EQUAL_UINT32( 300u, blockOffset );
    TEST_ASSERT_EQUAL_UINT32( 400u, repBlockOffset );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_XferList_SrcOffset2D( node, GPDMA_CHANNEL_LINEAR, &blockOffset, &repBlockOffset ) );
    TEST_ASSERT_EQUAL_UINT32( 0u, blockOffset );
    TEST_ASSERT_EQUAL_UINT32( 0u, repBlockOffset );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_XferList_DstOffset2D( node, GPDMA_CHANNEL_LINEAR, &blockOffset, &repBlockOffset ) );
    TEST_ASSERT_EQUAL_UINT32( 0u, blockOffset );
    TEST_ASSERT_EQUAL_UINT32( 0u, repBlockOffset );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_XferList_SrcOffset2D( node, GPDMA_CHANNEL_LINEAR, 1u, 1u ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_XferList_DstOffset2D( node, GPDMA_CHANNEL_LINEAR, 1u, 1u ) );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_XferList_SrcOffset2D( GPDMA_NULL_PTR, GPDMA_CHANNEL_LINEAR_2D, 1u, 1u ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_XferList_DstOffset2D( node, GPDMA_CHANNEL_OPTION_CNT, 1u, 1u ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Get_XferList_SrcOffset2D( node, GPDMA_CHANNEL_LINEAR_2D, GPDMA_NULL_PTR, &repBlockOffset ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Get_XferList_DstOffset2D( node, GPDMA_CHANNEL_LINEAR_2D, &blockOffset, GPDMA_NULL_PTR ) );
}


/**
 * \brief   Interrupt disable functions clear their own enable bit only.
 *
 * \details Enables all interrupts of channel 4 (TC, HT, DTE, USE, ULE, TO, SUSP), then
 *          disables half transfer, transfer error, configuration error, configuration update
 *          error, trigger overrun and suspension interrupt one by one.
 *
 * \par Expected results
 * - Every function returns GPDMA_REQUEST_OK and clears exactly its enable bit (HTIE,
 *   DTEIE, USEIE, ULEIE, TOIE, SUSPIE), transfer complete interrupt stays enabled.
 * - Invalid peripheral / channel: GPDMA_REQUEST_ERROR.
 */
void Ut_Gpdma_IrqInactive_EachEvent_ClearsOwnEnableBit( void )
{
    const uint32_t allBits = DMA_CCR_TCIE | DMA_CCR_HTIE | DMA_CCR_DTEIE | DMA_CCR_USEIE | DMA_CCR_ULEIE | DMA_CCR_TOIE | DMA_CCR_SUSPIE;

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_TransferCompleteIrqActive  ( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_HalfTransferIrqActive      ( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_TransferErrorIrqActive     ( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_ConfigErrorIrqActive       ( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_ConfigUpdateErrorIrqActive ( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_TriggerOverrunIrqActive    ( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_SuspensionIrqActive        ( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_EQUAL_HEX32( allBits, UT_GPDMA1_CH( GPDMA_CHANNEL_4 )->CCR );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_HalfTransferIrqInactive( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_EQUAL_HEX32( allBits & ~DMA_CCR_HTIE, UT_GPDMA1_CH( GPDMA_CHANNEL_4 )->CCR );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_TransferErrorIrqInactive( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_EQUAL_HEX32( allBits & ~( DMA_CCR_HTIE | DMA_CCR_DTEIE ), UT_GPDMA1_CH( GPDMA_CHANNEL_4 )->CCR );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_ConfigErrorIrqInactive( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_EQUAL_HEX32( allBits & ~( DMA_CCR_HTIE | DMA_CCR_DTEIE | DMA_CCR_USEIE ), UT_GPDMA1_CH( GPDMA_CHANNEL_4 )->CCR );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_ConfigUpdateErrorIrqInactive( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_EQUAL_HEX32( allBits & ~( DMA_CCR_HTIE | DMA_CCR_DTEIE | DMA_CCR_USEIE | DMA_CCR_ULEIE ), UT_GPDMA1_CH( GPDMA_CHANNEL_4 )->CCR );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_TriggerOverrunIrqInactive( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_EQUAL_HEX32( allBits & ~( DMA_CCR_HTIE | DMA_CCR_DTEIE | DMA_CCR_USEIE | DMA_CCR_ULEIE | DMA_CCR_TOIE ), UT_GPDMA1_CH( GPDMA_CHANNEL_4 )->CCR );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_SuspensionIrqInactive( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_EQUAL_HEX32( DMA_CCR_TCIE, UT_GPDMA1_CH( GPDMA_CHANNEL_4 )->CCR );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_HalfTransferIrqInactive      ( GPDMA_PERIPH_CNT, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_TransferErrorIrqInactive     ( GPDMA_PERIPH_1,   GPDMA_CHANNEL_CNT ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_ConfigErrorIrqInactive       ( GPDMA_PERIPH_CNT, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_ConfigUpdateErrorIrqInactive ( GPDMA_PERIPH_1,   GPDMA_CHANNEL_CNT ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_TriggerOverrunIrqInactive    ( GPDMA_PERIPH_CNT, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_SuspensionIrqInactive        ( GPDMA_PERIPH_1,   GPDMA_CHANNEL_CNT ) );
}


/**
 * \brief   Channel interrupt line is activated and deactivated in NVIC.
 *
 * \details Calls Gpdma_Set_InterruptActive() / Gpdma_Set_InterruptInactive() for GPDMA1
 *          channel 4 (NVIC line of the channel), NVIC mock reports success and then error.
 *
 * \par Expected results
 * - GPDMA_REQUEST_OK when NVIC succeeds, GPDMA_REQUEST_ERROR when NVIC reports error.
 * - Invalid peripheral / channel: GPDMA_REQUEST_ERROR, NVIC is not called (strict mock).
 */
void Ut_Gpdma_Set_Interrupt_ActiveInactive_CallsNvicOfChannel( void )
{
    Nvic_Set_PeriphIrq_Active_ExpectAndReturn( NVIC_PERIPH_IRQ_GPDMA1_CHANNEL4, NVIC_REQUEST_OK );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_InterruptActive( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );

    Nvic_Set_PeriphIrq_Active_ExpectAndReturn( NVIC_PERIPH_IRQ_GPDMA1_CHANNEL4, NVIC_REQUEST_ERROR );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_InterruptActive( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );

    Nvic_Set_PeriphIrq_Inactive_ExpectAndReturn( NVIC_PERIPH_IRQ_GPDMA1_CHANNEL4, NVIC_REQUEST_OK );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_InterruptInactive( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );

    Nvic_Set_PeriphIrq_Inactive_ExpectAndReturn( NVIC_PERIPH_IRQ_GPDMA1_CHANNEL4, NVIC_REQUEST_ERROR );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_InterruptInactive( GPDMA_PERIPH_1, GPDMA_CHANNEL_4 ) );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_InterruptActive  ( GPDMA_PERIPH_CNT, GPDMA_CHANNEL_4 ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Set_InterruptInactive( GPDMA_PERIPH_1,   GPDMA_CHANNEL_CNT ) );
}


/**
 * \brief   Interrupt handler of every GPDMA1 channel serves its own channel.
 *
 * \details For every channel of GPDMA1: registers are reset, the channel is initialized with
 *          a transfer complete callback, TCF of the channel is preset and the ISR captured
 *          from NVIC is called.
 *
 * \par Expected results
 * - ISR registered in NVIC for the channel.
 * - Transfer complete callback called once, TCF of the channel cleared by CFCR.
 */
void Ut_Gpdma_Isr_EveryChannel_CallsOwnCallback( void )
{
    for( uint32_t channelIdx = 0u; GPDMA_CHANNEL_CNT > channelIdx; channelIdx++ )
    {
        gpdma_ConfigStruct_t config;

        TEST_ASSERT_EQUAL( REGMEM_REQUEST_OK, RegMem_Reset() );
        utGpdma_ChannelIsr = GPDMA_NULL_PTR;
        utGpdma_TcCnt      = 0u;

        Ut_Gpdma_Get_Config( &config, (gpdma_ChannelId_t)channelIdx, UT_GPDMA_LIST_OFFSET_A );
        Ut_Gpdma_Expect_ClockActivation( RCC_FUNCTION_INACTIVE );
        TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Init( &config ) );
        TEST_ASSERT_NOT_NULL( utGpdma_ChannelIsr );

        UT_GPDMA1_CH( channelIdx )->CSR = DMA_CSR_TCF;

        utGpdma_ChannelIsr();

        TEST_ASSERT_EQUAL_UINT32( 1u, utGpdma_TcCnt );
        TEST_ASSERT_EQUAL_HEX32( DMA_CFCR_TCF, UT_GPDMA1_CH( channelIdx )->CFCR );
    }
}

/* =========================== DEINITIALIZATION ============================= */

/**
 * \brief   Gpdma_Deinit() keeps GPDMA clock while other channel is used.
 *
 * \details Initializes channels 2 and 3, deinitializes channel 2 and calls ISR of
 *          channel 2 with pending TCF. Only clock state read is allowed.
 * \note    Task AB#227: Gpdma_Deinit disabled the clock of the whole peripheral
 *          (other channels stopped) and left the channel itself configured.
 *
 * \par Expected results
 * - GPDMA_REQUEST_OK and GPDMA1 clock is not disabled.
 * - Channel 2: interrupts disabled, channel reset, callback released (ISR calls nothing).
 * - Channel 3: interrupts still enabled.
 */
void Ut_Gpdma_Deinit_OtherChannelInUse_KeepsPeripheralClock( void )
{
    gpdma_ConfigStruct_t configA;
    gpdma_ConfigStruct_t configB;
    nvic_IsrCallback_t   isrChannelA = GPDMA_NULL_PTR;

    Ut_Gpdma_Get_Config( &configA, GPDMA_CHANNEL_2, UT_GPDMA_LIST_OFFSET_A );
    Ut_Gpdma_Get_Config( &configB, GPDMA_CHANNEL_3, UT_GPDMA_LIST_OFFSET_B );

    Ut_Gpdma_Expect_ClockActivation( RCC_FUNCTION_INACTIVE );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Init( &configA ) );
    isrChannelA = utGpdma_ChannelIsr;
    Ut_Gpdma_Expect_ClockActivation( RCC_FUNCTION_ACTIVE );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Init( &configB ) );

    /* Clock state may be read, but GPDMA1 clock must not be disabled (channel 3 in use) */
    Rcc_Get_PeriphState_IgnoreAndReturn( RCC_REQUEST_OK );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Deinit( GPDMA_PERIPH_1, GPDMA_CHANNEL_2 ) );

    TEST_ASSERT_BITS_LOW( DMA_CCR_TCIE | DMA_CCR_DTEIE, UT_GPDMA1_CH( GPDMA_CHANNEL_2 )->CCR );
    TEST_ASSERT_BITS_HIGH( DMA_CCR_RESET,               UT_GPDMA1_CH( GPDMA_CHANNEL_2 )->CCR );    /* Emulated register keeps the reset request */
    TEST_ASSERT_BITS_HIGH( DMA_CCR_TCIE | DMA_CCR_DTEIE, UT_GPDMA1_CH( GPDMA_CHANNEL_3 )->CCR );

    UT_GPDMA1_CH( GPDMA_CHANNEL_2 )->CSR = DMA_CSR_TCF;
    isrChannelA();
    TEST_ASSERT_EQUAL_UINT32( 0u, utGpdma_TcCnt );
}


/**
 * \brief   Gpdma_Deinit() of the last used channel disables GPDMA clock.
 *
 * \details Initializes channel 2, deinitializes it, initializes it again.
 * \note    Task AB#227: clock is disabled only when no channel of the peripheral is used.
 *
 * \par Expected results
 * - GPDMA_REQUEST_OK, GPDMA1 clock disabled (active before).
 * - Channel can be initialized again (clock activated again).
 */
void Ut_Gpdma_Deinit_LastChannel_DisablesPeripheralClock( void )
{
    static rcc_FunctionState_t clockActive = RCC_FUNCTION_ACTIVE;
    gpdma_ConfigStruct_t       config;

    Ut_Gpdma_Get_Config( &config, GPDMA_CHANNEL_2, UT_GPDMA_LIST_OFFSET_A );

    Ut_Gpdma_Expect_ClockActivation( RCC_FUNCTION_INACTIVE );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Init( &config ) );

    Rcc_Get_PeriphState_ExpectAndReturn( RCC_PERIPH_GPDMA1, GPDMA_NULL_PTR, RCC_REQUEST_OK );
    Rcc_Get_PeriphState_IgnoreArg_funcState();
    Rcc_Get_PeriphState_ReturnThruPtr_funcState( &clockActive );
    Rcc_Set_PeriphInactive_ExpectAndReturn( RCC_PERIPH_GPDMA1, RCC_REQUEST_OK );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Deinit( GPDMA_PERIPH_1, GPDMA_CHANNEL_2 ) );

    Ut_Gpdma_Expect_ClockActivation( RCC_FUNCTION_INACTIVE );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Init( &config ) );
}


/**
 * \brief   Gpdma_Deinit() rejects invalid arguments.
 *
 * \details Calls Gpdma_Deinit() with invalid peripheral and invalid channel.
 *
 * \par Expected results
 * - GPDMA_REQUEST_ERROR is returned in both cases.
 */
void Ut_Gpdma_Deinit_InvalidArgs_ReturnsError( void )
{
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Deinit( GPDMA_PERIPH_CNT, GPDMA_CHANNEL_0 ) );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_ERROR, Gpdma_Deinit( GPDMA_PERIPH_1,   GPDMA_CHANNEL_CNT ) );
}

/* ========================== STM32H7R / H7S PORTS ============================= */

/**
 * \brief   Gpdma_Init() selects the default ports of GPDMA1 (STM32H7R / H7S).
 *
 * \details Initializes GPDMA1 channel 2 with one memory to USART1 transfer with default
 *          source and destination ports.
 *
 * \par Expected results
 * - Source and destination on port 0 (CTR1.SAP / DAP cleared) in the channel registers and
 *   in the transfer list node (ST STM32CubeH7RS examples: GPDMA1 accesses memories and
 *   peripherals through port 0).
 * - Transfer list nodes loaded through port 1 (CCR.LAP set).
 */
void Ut_Gpdma_Init_Gpdma1DefaultPorts_Port0AndLinkPort1( void )
{
    gpdma_ConfigStruct_t config;
    gpdma_PortId_t       port = GPDMA_PORT_CNT;

    Ut_Gpdma_Get_Config( &config, UT_GPDMA_CH_LINEAR, UT_GPDMA_LIST_OFFSET_A );
    Ut_Gpdma_Expect_ClockActivation( RCC_FUNCTION_INACTIVE );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Init( &config ) );

    TEST_ASSERT_BITS_LOW( DMA_CTR1_SAP | DMA_CTR1_DAP, UT_GPDMA1_CH( UT_GPDMA_CH_LINEAR )->CTR1 );
    TEST_ASSERT_BITS_HIGH( DMA_CCR_LAP,                UT_GPDMA1_CH( UT_GPDMA_CH_LINEAR )->CCR );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_XferList_SrcPort( &config.XferList[ 0 ], GPDMA_CHANNEL_LINEAR, &port ) );
    TEST_ASSERT_EQUAL( GPDMA_PORT_0, port );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_XferList_DestPort( &config.XferList[ 0 ], GPDMA_CHANNEL_LINEAR, &port ) );
    TEST_ASSERT_EQUAL( GPDMA_PORT_0, port );
}


/**
 * \brief   Gpdma_Init() configures HPDMA1 channel with the default ports (STM32H7R / H7S).
 *
 * \details Initializes HPDMA1 (GPDMA_PERIPH_2) 2D channel 12 with one memory to UART4 transfer
 *          (request GPDMA_REQ_HPDMA1_UART4_TX) and default ports, then calls the captured
 *          ISR with the transfer complete flag.
 *
 * \par Expected results
 * - HPDMA1 clock activated, REQSEL = HPDMA1 UART4 TX request, CDAR = UART4 TDR.
 * - Memory side on AXI port 0 (SAP cleared), peripheral side on AHB port 1 (DAP set) in the
 *   channel registers and in the transfer list node, nodes loaded through port 0 (LAP
 *   cleared) - ST STM32CubeH7RS HPDMA examples.
 * - Transfer complete callback called once.
 */
void Ut_Gpdma_Init_Hpdma1DefaultPorts_PeriphOnPort1( void )
{
    static rcc_FunctionState_t clockState = RCC_FUNCTION_INACTIVE;
    gpdma_ConfigStruct_t       config;
    gpdma_PortId_t             port       = GPDMA_PORT_CNT;

    Ut_Gpdma_Get_Config( &config, GPDMA_CHANNEL_12, UT_GPDMA_LIST_OFFSET_B );
    config.PeriphId                         = GPDMA_PERIPH_2;
    utGpdma_XferConfig[ 0 ].RequestSource   = GPDMA_REQ_HPDMA1_UART4_TX;
    utGpdma_XferConfig[ 0 ].DestinationAddr = (gpdma_DstAddr_t)(uintptr_t)&UART4->TDR;

    Rcc_Get_PeriphState_ExpectAndReturn( RCC_PERIPH_HPDMA1, GPDMA_NULL_PTR, RCC_REQUEST_OK );
    Rcc_Get_PeriphState_IgnoreArg_funcState();
    Rcc_Get_PeriphState_ReturnThruPtr_funcState( &clockState );
    Rcc_Set_PeriphActive_ExpectAndReturn( RCC_PERIPH_HPDMA1, RCC_REQUEST_OK );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Init( &config ) );

    TEST_ASSERT_EQUAL_HEX32( LL_HPDMA1_REQUEST_UART4_TX,          UT_HPDMA1_CH( GPDMA_CHANNEL_12 )->CTR2 & DMA_CTR2_REQSEL );
    TEST_ASSERT_EQUAL_HEX32( (uint32_t)(uintptr_t)&UART4->TDR,    UT_HPDMA1_CH( GPDMA_CHANNEL_12 )->CDAR );
    TEST_ASSERT_BITS_LOW( DMA_CTR1_SAP,                           UT_HPDMA1_CH( GPDMA_CHANNEL_12 )->CTR1 );
    TEST_ASSERT_BITS_HIGH( DMA_CTR1_DAP,                          UT_HPDMA1_CH( GPDMA_CHANNEL_12 )->CTR1 );
    TEST_ASSERT_BITS_LOW( DMA_CCR_LAP,                            UT_HPDMA1_CH( GPDMA_CHANNEL_12 )->CCR );

    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_XferList_SrcPort( &config.XferList[ 0 ], GPDMA_CHANNEL_LINEAR_2D, &port ) );
    TEST_ASSERT_EQUAL( GPDMA_PORT_0, port );
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_XferList_DestPort( &config.XferList[ 0 ], GPDMA_CHANNEL_LINEAR_2D, &port ) );
    TEST_ASSERT_EQUAL( GPDMA_PORT_1, port );

    TEST_ASSERT_NOT_NULL( utGpdma_ChannelIsr );
    UT_HPDMA1_CH( GPDMA_CHANNEL_12 )->CSR = DMA_CSR_TCF;
    utGpdma_ChannelIsr();
    TEST_ASSERT_EQUAL_UINT32( 1u, utGpdma_TcCnt );
}


/**
 * \brief   Transfer list port setters resolve GPDMA_PORT_DEFAULT to port 0 (STM32H7R / H7S).
 *
 * \details For both channel types and every transfer direction writes port 1 and then the
 *          default port as source and destination port of a node in emulated SRAM.
 *
 * \par Expected results
 * - Default port reads back as port 0 (GPDMA1 accesses memories and peripherals through
 *   port 0), explicit port 1 reads back as port 1.
 */
void Ut_Gpdma_XferList_DefaultPort_Port0( void )
{
    volatile gpdma_XferList_t * const node = REGMEM_SRAM_PTR( volatile gpdma_XferList_t, UT_GPDMA_LIST_OFFSET_A );
    gpdma_PortId_t                    port = GPDMA_PORT_CNT;

    for( uint32_t typeIdx = 0u; (uint32_t)GPDMA_CHANNEL_OPTION_CNT > typeIdx; typeIdx++ )
    {
        const gpdma_ChannelType_t channelType = (gpdma_ChannelType_t)typeIdx;

        for( uint32_t dirIdx = 0u; (uint32_t)GPDMA_DIR_CNT > dirIdx; dirIdx++ )
        {
            const gpdma_Direction_t direction = (gpdma_Direction_t)dirIdx;

            TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_XferList_SrcPort( node, channelType, GPDMA_PORT_1, direction ) );
            TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_XferList_SrcPort( node, channelType, &port ) );
            TEST_ASSERT_EQUAL( GPDMA_PORT_1, port );
            TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_XferList_SrcPort( node, channelType, GPDMA_PORT_DEFAULT, direction ) );
            TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_XferList_SrcPort( node, channelType, &port ) );
            TEST_ASSERT_EQUAL( GPDMA_PORT_0, port );

            TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_XferList_DestPort( node, channelType, GPDMA_PORT_1, direction ) );
            TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_XferList_DestPort( node, channelType, &port ) );
            TEST_ASSERT_EQUAL( GPDMA_PORT_1, port );
            TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Set_XferList_DestPort( node, channelType, GPDMA_PORT_DEFAULT, direction ) );
            TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_XferList_DestPort( node, channelType, &port ) );
            TEST_ASSERT_EQUAL( GPDMA_PORT_0, port );
        }
    }
}


/* =========================== LOCAL FUNCTIONS ============================== */

/** Stub of Nvic_Set_PeriphIrq_Handler - stores registered channel ISR */
static nvic_RequestState_t Ut_Gpdma_NvicSetHandlerStub( nvic_PeriphIrqList_t irqId, const nvic_IsrCallback_t irqHandler, int callCnt )
{
    (void)irqId;
    (void)callCnt;

    utGpdma_ChannelIsr = irqHandler;

    return ( NVIC_REQUEST_OK );
}


static void Ut_Gpdma_TcCallback( void )
{
    utGpdma_TcCnt++;
}


static void Ut_Gpdma_HtCallback( void )
{
    utGpdma_HtCnt++;
}


static void Ut_Gpdma_ErrCallback( gpdma_ErrorMaskId_t errorId )
{
    utGpdma_ErrCnt++;
    utGpdma_LastError = errorId;
}


/** Returns memory to USART1 transfer configuration */
static void Ut_Gpdma_Get_XferConfig( gpdma_TransferConfig_t * const xferConfig )
{
    *xferConfig = (gpdma_TransferConfig_t){ 0 };

    xferConfig->Direction              = GPDMA_DIR_MEMORY_TO_PERIPH;
    xferConfig->XferListExecMode       = GPDMA_XFER_LIST_EXEC_ONCE;
    xferConfig->EventMode              = GPDMA_TRANSFER_EVENT_BLOCK;
    xferConfig->TriggerType            = GPDMA_TRG_NOT_USED;
    xferConfig->TriggerSource          = GPDMA_TRG_EXTIT0_SYNC;
    xferConfig->TriggerMode            = GPDMA_TRIGGER_BLOCK;
    xferConfig->RequestSource          = GPDMA_REQ_USART1_TX;
    xferConfig->RequestMode            = GPDMA_PERIPH_REQ_SINGLE;
    xferConfig->BlockSize              = UT_GPDMA_BLOCK_SIZE;
    xferConfig->BlockRepetitionCount   = 0u;
    xferConfig->SourceAddr             = UT_GPDMA_SRC_ADDR;
    xferConfig->SourceDataSize         = GPDMA_DATA_SIZE_8BITS;
    xferConfig->SourceBurstLength      = 1u;
    xferConfig->SourceAddrMode         = GPDMA_ADDR_INCREMENT;
    xferConfig->SourcePortId           = GPDMA_PORT_DEFAULT;
    xferConfig->SourceDataOp           = GPDMA_SRC_DATA_PRESERVE;
    xferConfig->DestinationAddr        = (gpdma_DstAddr_t)(uintptr_t)&USART1->TDR;
    xferConfig->DestinationDataSize    = GPDMA_DATA_SIZE_8BITS;
    xferConfig->DestinationBurstLength = 1u;
    xferConfig->DestinationAddrMode    = GPDMA_ADDR_STATIC;
    xferConfig->DestinationPortId      = GPDMA_PORT_DEFAULT;
    xferConfig->DestinationDataOp      = GPDMA_DEST_DATA_PRESERVE;
}


/** Returns channel configuration with single transfer, list in emulated SRAM */
static void Ut_Gpdma_Get_Config( gpdma_ConfigStruct_t * const config, gpdma_ChannelId_t channelId, uint32_t sramOffset )
{
    TEST_ASSERT_EQUAL( GPDMA_REQUEST_OK, Gpdma_Get_DefaultConfig( config ) );

    Ut_Gpdma_Get_XferConfig( &utGpdma_XferConfig[ 0 ] );

    config->ChannelId           = channelId;
    config->TransferConfig      = utGpdma_XferConfig;
    config->TransfersCount      = 1u;
    config->XferList            = REGMEM_SRAM_PTR( volatile gpdma_XferList_t, sramOffset );
    config->TransferCompleteIsr = Ut_Gpdma_TcCallback;
    config->ErrorIsr            = Ut_Gpdma_ErrCallback;
    config->ErrorMask           = GPDMA_ERROR_TRANSFER;
}


/** Expects GPDMA1 clock state request (and activation if clock is inactive) */
static void Ut_Gpdma_Expect_ClockActivation( rcc_FunctionState_t clockState )
{
    static rcc_FunctionState_t state;

    state = clockState;

    Rcc_Get_PeriphState_ExpectAndReturn( RCC_PERIPH_GPDMA1, GPDMA_NULL_PTR, RCC_REQUEST_OK );
    Rcc_Get_PeriphState_IgnoreArg_funcState();
    Rcc_Get_PeriphState_ReturnThruPtr_funcState( &state );

    if( RCC_FUNCTION_INACTIVE == clockState )
    {
        Rcc_Set_PeriphActive_ExpectAndReturn( RCC_PERIPH_GPDMA1, RCC_REQUEST_OK );
    }
    else
    {
        /* Clock already active */
    }
}
