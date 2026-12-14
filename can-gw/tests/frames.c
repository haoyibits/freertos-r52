/* Host checks. From can-gw: cc -std=c11 -I. -I../can tests/frames.c -o /tmp/gcan-frames && /tmp/gcan-frames */
#include <assert.h>
#include "demo_payload.h"
#include "mcan_rx.h"

static void check_rx( void )
{
    const uint8_t lengths[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 32, 48, 64 };
    uint32_t element[ 18 ] = { 0 };
    McanFrame_t frame = { 0 };

    for( uint32_t i = 0; i < 16; ++i )
    {
        element[ i + 2 ] = 0x44332211u;
    }

    for( uint32_t dlc = 0; dlc < 16; ++dlc )
    {
        uint32_t classic[ 2 ] = { 0, dlc << 16 };
        assert( prvDecodeRx( classic, &frame ) == MCAN_ERR_FORMAT );
        element[ 0 ] = ( 0x121u << 18 ) | ( ( dlc & 1u ) << 31 );
        element[ 1 ] = ( 1u << 21 ) | ( ( dlc & 2u ) << 19 ) | ( dlc << 16 );
        assert( prvDecodeRx( element, &frame ) == MCAN_OK );
        assert( frame.ulId == 0x121 && frame.ucLength == lengths[ dlc ] );
        assert( frame.ucEsi == ( dlc & 1u ) && frame.ucBrs == ( ( dlc >> 1 ) & 1u ) );
        for( uint32_t b = 0; b < frame.ucLength; ++b )
        {
            assert( frame.aucData[ b ] == ( 1 + b % 4 ) * 0x11u );
        }
    }

    element[ 0 ] = 1u << 30;
    assert( prvDecodeRx( element, &frame ) == MCAN_ERR_FORMAT );
    element[ 0 ] = 1u << 29;
    assert( prvDecodeRx( element, &frame ) == MCAN_ERR_FORMAT );
}

static void check_demo( void )
{
    uint8_t input[ 64 ];
    memset( input, 0xAA, sizeof( input ) );
    uint32_t stamp = 0x12345678, received = 0;
    for( uint32_t n = 0; n <= 64; ++n )
    {
        struct canfd_frame frame = { 0 };
        int timed = xDemoEncode( &frame, input, n, 0 );
        assert( timed == ( n <= 56 ) );
        if( timed )
        {
            memcpy( frame.data + frame.len - 4, &stamp, 4 );
        }

        const uint8_t * data = frame.data;
        uint32_t length = frame.len;
        assert( xDemoDecode( &frame, &data, &length, &received ) == timed );
        assert( length == ( timed ? n : 64 ) && memcmp( data, input, n ) == 0 );
        assert( !timed || received == stamp );
    }

    struct canfd_frame raw = { .len = 8, .data = { 1, 2, 3, 4, 5, 6, 7, 8 } };
    const uint8_t * data = raw.data;
    uint32_t length = 8;
    assert( !xDemoDecode( &raw, &data, &length, &received ) );
    assert( length == 8 && data[ 7 ] == 8 );
    raw.len = 4;
    assert( !xDemoDecode( &raw, &data, &length, &received ) );
    struct canfd_frame echo = { 0 };
    assert( xDemoEncode( &echo, input, 1, 1 ) && echo.len == 8 );
    memcpy( echo.data + 4, &stamp, 4 );
    assert( xDemoDecode( &echo, &data, &length, &received ) );
    assert( length == 1 && data[ 0 ] == input[ 0 ] && received == stamp );
}

int main( void )
{
    check_rx();
    check_demo();
    return 0;
}
