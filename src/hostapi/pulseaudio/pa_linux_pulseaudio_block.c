
/*
 * PulseAudio host to play natively in Linux based systems without
 * ALSA emulation
 *
 * Copyright (c) 2014-2022 Tuukka Pasanen <tuukka.pasanen@ilmi.fi>
 * Copyright (c) 2016 Sqweek
 *
 * Based on the Open Source API proposed by Ross Bencina
 * Copyright (c) 1999-2002 Ross Bencina, Phil Burk
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files
 * (the "Software"), to deal in the Software without restriction,
 * including without limitation the rights to use, copy, modify, merge,
 * publish, distribute, sublicense, and/or sell copies of the Software,
 * and to permit persons to whom the Software is furnished to do so,
 * subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR
 * ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF
 * CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION
 * WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

/*
 * The text above constitutes the entire PortAudio license; however,
 * the PortAudio community also makes the following non-binding requests:
 *
 * Any person wishing to distribute modifications to the Software is
 * requested to send the modifications to the original developer so that
 * they can be incorporated into the canonical version. It is also
 * requested that these non-binding requests be included along with the
 * license above.
 */

/** @file
 @ingroup common_src

 @brief PulseAudio implementation of support for a host API.

 This host API implements PulseAudio support for portaudio
 it has callback mode and normal write mode support
*/

#include "pa_linux_pulseaudio_block_internal.h"
#include <unistd.h>

/*
    As separate stream interfaces are used for blocking and callback
    streams, the following functions can be guaranteed to only be called
    for blocking streams.
*/

/* locks the Pulse Main loop when not called from it */
static void lock( pa_threaded_mainloop *m ) {
    if (!pa_threaded_mainloop_in_thread( m )) {
        pa_threaded_mainloop_lock( m );
    }
}

/* unlocks the Pulse Main loop when not called from it */
static void unlock( pa_threaded_mainloop *m ) {
    if (!pa_threaded_mainloop_in_thread( m )) {
        pa_threaded_mainloop_unlock( m );
    }
}

static void success_cb(pa_stream *s, int success, void *userdata)
{
    PaPulseAudio_Stream *l_ptrStream = (PaPulseAudio_Stream *) userdata;
    pa_threaded_mainloop_signal( l_ptrStream->mainloop, 0 );
}

/* This is left for future use! */
void PaPulseAudio_StreamStartedBlock( pa_stream * stream,
                                   void *userdata )
{
    PaPulseAudio_Stream *l_ptrStream = (PaPulseAudio_Stream *) userdata;
    pa_threaded_mainloop_signal( l_ptrStream->mainloop,
                                 0 );
}


/*
    When CloseStream() is called, the multi-api layer ensures that
    the stream has already been stopped or aborted.
*/
PaError PaPulseAudio_CloseStreamBlock( PaStream * s )
{
    PaError result = paNoError;
    PaPulseAudio_Stream *stream = (PaPulseAudio_Stream *) s;
    PaPulseAudio_HostApiRepresentation *l_ptrPulseAudioHostApi = stream->hostapi;
    pa_operation *l_ptrOperation = NULL;
    int l_iLoop = 0;
    int l_iError = 0;

    if( stream->outStream != NULL
        && pa_stream_get_state( stream->outStream ) == PA_STREAM_READY )
    {
        pa_threaded_mainloop_lock(stream->mainloop);

        /* Then we cancel all writing (if there is any)
         *  and wait for disconnetion (TERMINATION) which
         * can take a while for ethernet connections
         */
        pa_stream_cancel_write(stream->outStream);
        pa_stream_disconnect(stream->outStream);

        pa_threaded_mainloop_unlock(stream->mainloop);
    }

    if( stream->inStream != NULL
        && pa_stream_get_state( stream->inStream ) == PA_STREAM_READY )
    {
        pa_threaded_mainloop_lock( stream->mainloop );

        /* Then we disconnect stream and wait for
         * Termination
         */
        pa_stream_disconnect( stream->inStream );

        pa_threaded_mainloop_unlock( stream->mainloop );

    }

    /* Wait for termination for both */
    while(!l_iLoop)
    {
        if( stream->inStream != NULL
            && pa_stream_get_state( stream->inStream ) == PA_STREAM_TERMINATED )
        {
            pa_stream_unref( stream->inStream );
            stream->inStream = NULL;

        }

        if( stream->outStream != NULL
            && pa_stream_get_state(stream->outStream) == PA_STREAM_TERMINATED )
        {
            pa_stream_unref( stream->outStream );
            stream->outStream = NULL;
        }

        if((stream->outStream == NULL
           && stream->inStream == NULL)
           || l_iError >= 5000 )
        {
              l_iLoop = 1;
        }

        l_iError ++;
        usleep(100);
    }

    PaUtil_TerminateBufferProcessor( &stream->bufferProcessor );
    PaUtil_TerminateStreamRepresentation( &stream->streamRepresentation );

    PaUtil_FreeMemory( stream->sourceStreamName );
    PaUtil_FreeMemory( stream->sinkStreamName );
    PaUtil_FreeMemory(stream);

    return result;
}


PaError PaPulseAudio_StartStreamBlock( PaStream * s )
{
    PaError result = paNoError;
    PaPulseAudio_Stream *stream = (PaPulseAudio_Stream *) s;
    int streamStarted = 0;      /* So we can know whether we need to take the stream down */
    PaPulseAudio_HostApiRepresentation *l_ptrPulseAudioHostApi = stream->hostapi;
    const char *l_strName = NULL;
    pa_operation *l_ptrOperation = NULL;

    pa_threaded_mainloop_lock( l_ptrPulseAudioHostApi->mainloop );

    /* Ready the processor */
    PaUtil_ResetBufferProcessor( &stream->bufferProcessor );

    /* Adjust latencies if that is wanted
     * https://www.freedesktop.org/wiki/Software/PulseAudio/Documentation/Developer/Clients/LatencyControl/
     *
     * tlength is for Playback
     * fragsize if for Record
     */
    stream->bufferAttr.maxlength = (uint32_t)-1;
    /* @TODO There is mixed documentation on this!
     *
     * API documentation tlength and fragsize
     * should be '(uint32_t)-1' also but as '0' works
     * but it breaks something this should be
     * done as in documentation:
     * https://freedesktop.org/software/pulseaudio/doxygen/structpa__buffer__attr.html
     */
    stream->bufferAttr.tlength = 0;
    stream->bufferAttr.fragsize = 0;
    stream->bufferAttr.prebuf = (uint32_t)-1;
    stream->bufferAttr.minreq = (uint32_t)-1;
    stream->outputUnderflows = 0;

    if( stream->outStream != NULL )
    {
        /* Only change tlength if latency if more than Zero */
        if( stream->latency > 0 )
        {
            stream->bufferAttr.tlength = pa_usec_to_bytes( (pa_usec_t)(stream->latency * PA_USEC_PER_SEC), &stream->outSampleSpec );
        }

        /* Just keep on trucking if we are just corked*/
        if( pa_stream_get_state( stream->outStream ) == PA_STREAM_READY
            && pa_stream_is_corked( stream->outStream ) )
        {
           l_ptrOperation = pa_stream_cork( stream->outStream,
                                            0,
                                            success_cb,
                                            stream );

            while( pa_operation_get_state( l_ptrOperation ) == PA_OPERATION_RUNNING)
            {
                pa_threaded_mainloop_wait( l_ptrPulseAudioHostApi->mainloop );
            }

            pa_operation_unref( l_ptrOperation );
            l_ptrOperation = NULL;
        }
        else
        {

            if( stream->outDevice != paNoDevice )
            {
                PA_DEBUG( ("Portaudio %s: %d (%s)\n",
                          __FUNCTION__,
                          stream->outDevice,
                          l_ptrPulseAudioHostApi->pulseaudioDeviceNames[stream->
                                                                        outDevice]) );
            }

            PaDeviceIndex defaultOutputDevice;
            PaError result = PaUtil_DeviceIndexToHostApiDeviceIndex(
                    &defaultOutputDevice,
                    l_ptrPulseAudioHostApi->inheritedHostApiRep.info.defaultOutputDevice,
                    &(l_ptrPulseAudioHostApi->inheritedHostApiRep) );
            if(result == paNoError && stream->outDevice == defaultOutputDevice )
            {
                pa_stream_connect_playback( stream->outStream,
                                            NULL,
                                            &stream->bufferAttr,
                                            PA_STREAM_INTERPOLATE_TIMING |
                                            PA_STREAM_ADJUST_LATENCY |
                                            PA_STREAM_AUTO_TIMING_UPDATE,
                                            NULL,
                                            NULL );

            }
            else
            {

                pa_stream_connect_playback( stream->outStream,
                                            l_ptrPulseAudioHostApi->
                                            pulseaudioDeviceNames[stream->outDevice],
                                            &stream->bufferAttr,
                                            PA_STREAM_INTERPOLATE_TIMING |
                                            PA_STREAM_ADJUST_LATENCY |
                                            PA_STREAM_AUTO_TIMING_UPDATE |
                                            PA_STREAM_NO_REMIX_CHANNELS |
                                            PA_STREAM_NO_REMAP_CHANNELS |
                                            PA_STREAM_DONT_MOVE,
                                            NULL,
                                            NULL );
            }

            pa_stream_set_underflow_callback( stream->outStream,
                                              PaPulseAudio_StreamUnderflowCb,
                                              stream);
            pa_stream_set_started_callback( stream->outStream,
                                            PaPulseAudio_StreamStartedCb,
                                            stream );

            l_strName = NULL;
        }
    }

    if( stream->inStream != NULL )
    {
        /* Only change fragsize if latency if more than Zero */
        if ( stream->latency > 0 )
        {
            stream->bufferAttr.fragsize = pa_usec_to_bytes( (pa_usec_t)(stream->latency * PA_USEC_PER_SEC), &stream->inSampleSpec );
        }

        if( stream->inDevice != paNoDevice)
        {
            PA_DEBUG(("Portaudio %s: %d (%s)\n", __FUNCTION__, stream->inDevice,
                      l_ptrPulseAudioHostApi->pulseaudioDeviceNames[stream->
                                                                    inDevice]));
        }

        PaDeviceIndex defaultInputDevice;
        PaError result = PaUtil_DeviceIndexToHostApiDeviceIndex(
                &defaultInputDevice,
                l_ptrPulseAudioHostApi->inheritedHostApiRep.info.defaultInputDevice,
                &(l_ptrPulseAudioHostApi->inheritedHostApiRep) );
        if ( result == paNoError && stream->inDevice == defaultInputDevice )
        {
            pa_stream_connect_record( stream->inStream,
                                      NULL,
                                      &stream->bufferAttr,
                                      PA_STREAM_INTERPOLATE_TIMING |
                                      PA_STREAM_ADJUST_LATENCY |
                                      PA_STREAM_AUTO_TIMING_UPDATE);
        }
        else 
        {
            pa_stream_connect_record( stream->inStream,
                                      l_ptrPulseAudioHostApi->
                                      pulseaudioDeviceNames[stream->inDevice],
                                      &stream->bufferAttr,
                                      PA_STREAM_INTERPOLATE_TIMING |
                                      PA_STREAM_ADJUST_LATENCY |
                                      PA_STREAM_AUTO_TIMING_UPDATE |
                                      PA_STREAM_NO_REMIX_CHANNELS |
                                      PA_STREAM_NO_REMAP_CHANNELS |
                                      PA_STREAM_DONT_MOVE);
        }
        pa_stream_set_underflow_callback( stream->inStream,
                                          PaPulseAudio_StreamUnderflowCb,
                                          stream);

        pa_stream_set_started_callback( stream->inStream,
                                        PaPulseAudio_StreamStartedCb,
                                        stream );

    }

    pa_threaded_mainloop_unlock( l_ptrPulseAudioHostApi->mainloop );

    if( stream->outStream != NULL
        || stream->inStream != NULL )
    {
        while( 1)
        {
            pa_threaded_mainloop_lock( l_ptrPulseAudioHostApi->mainloop );
            if( stream->outStream != NULL)
            {
                if( PA_STREAM_READY == pa_stream_get_state( stream->outStream ))
                {
                    stream->isActive = 1;
                    stream->isStopped = 0;
                }
            }

            else if( stream->inStream != NULL )
            {
                if( PA_STREAM_READY == pa_stream_get_state( stream->inStream ))
                {
                    stream->isActive = 1;
                    stream->isStopped = 0;
                }
            }

            else
            {
                break;
            }

            if( stream->isActive == 1 )
            {
                break;
            }
            pa_threaded_mainloop_unlock( l_ptrPulseAudioHostApi->mainloop );

            usleep(1000);
        }

    }

    else
    {
        goto error;
    }

    /* Allways unlock.. so we don't get locked */
  end:
    pa_threaded_mainloop_unlock( l_ptrPulseAudioHostApi->mainloop );
    return result;
  error:

    if( streamStarted )
    {
        PaPulseAudio_AbortStreamBlock( stream );
    }

    stream->isActive = 0;
    result = paNotInitialized;

    goto end;
}


PaError PaPulseAudio_ReadStreamBlock( PaStream * s,
                                      void *buffer,
                                      unsigned long frames )
{
    PaPulseAudio_Stream *l_ptrStream = (PaPulseAudio_Stream *) s;
    PaPulseAudio_HostApiRepresentation *l_ptrPulseAudioHostApi =
        l_ptrStream->hostapi;
    PaError l_iRet = 0;
    size_t l_lReadable = 0;
    uint8_t *l_ptrData = (uint8_t *) buffer;
    long l_lLength = (frames * l_ptrStream->inputFrameSize);

    lock( l_ptrStream->mainloop );
    while( l_lLength > 0)
    {
        PA_PULSEAUDIO_IS_ERROR(l_ptrStream, paStreamIsStopped)

        PaPulseAudio_Lock( l_ptrStream->mainloop );
        long l_read = PaUtil_ReadRingBuffer( &l_ptrStream->inputRing, l_ptrData,
                                             l_lLength );
        l_ptrData += l_read;
        l_lLength -= l_read;
        if( l_lLength > 0 )
            pa_threaded_mainloop_wait( l_ptrStream->mainloop );

        PaPulseAudio_UnLock( l_ptrStream->mainloop );

        if( l_lLength > 0 )
        {
            /* Sleep small amount of time not burn CPU
            * we block anyway so this is bearable
            */
            usleep(100);
        }
    }
    unlock( l_ptrStream->mainloop );
    return paNoError;
}


PaError PaPulseAudio_WriteStreamBlock( PaStream * s,
                                       const void *buffer,
                                       unsigned long frames )
{
    PaPulseAudio_Stream *l_ptrStream = (PaPulseAudio_Stream *) s;
    PaPulseAudio_HostApiRepresentation *l_ptrPulseAudioHostApi =
        l_ptrStream->hostapi;
    int l_iRet = 0;
    size_t l_lWritable = 0;
    uint8_t *l_ptrData = (uint8_t *) buffer;
    long l_lLength = (frames * l_ptrStream->outputFrameSize);
    pa_operation *l_ptrOperation = NULL;

    PaUtil_BeginCpuLoadMeasurement( &l_ptrStream->cpuLoadMeasurer );

    while( l_lLength > 0)
    {
        PA_PULSEAUDIO_IS_ERROR(l_ptrStream, paStreamIsStopped)

        PaPulseAudio_Lock( l_ptrStream->mainloop );
        l_lWritable = pa_stream_writable_size( l_ptrStream->outStream );
        PaPulseAudio_UnLock( l_ptrStream->mainloop );

        if( l_lWritable > 0 )
        {
           if( l_lLength < l_lWritable )
           {
                l_lWritable = l_lLength;
           }
           PaPulseAudio_Lock( l_ptrStream->mainloop );
           l_iRet = pa_stream_write( l_ptrStream->outStream,
                                     l_ptrData,
                                     l_lWritable,
                                     NULL,
                                     0,
                                     PA_SEEK_RELATIVE );

            l_ptrOperation = pa_stream_update_timing_info( l_ptrStream->outStream,
                                                           &success_cb,
                                                           l_ptrStream );
            
            if (l_ptrOperation) {
                if (!pa_threaded_mainloop_in_thread( l_ptrStream->mainloop )) {
                    while( pa_operation_get_state( l_ptrOperation ) == PA_OPERATION_RUNNING)
                    {
                        pa_threaded_mainloop_wait( l_ptrStream->mainloop );
                    }
                }
                pa_operation_unref( l_ptrOperation );
                l_ptrOperation = NULL;
            }

            PaPulseAudio_Lock( l_ptrStream->mainloop );

            pa_operation_unref( l_ptrOperation );
            l_ptrOperation = NULL;

            PaPulseAudio_UnLock( l_ptrStream->mainloop );

            l_ptrData += l_lWritable;
            l_lLength -= l_lWritable;
        }

        if( l_lLength > 0 )
        {
            /* Sleep small amount of time not burn CPU
            * we block anyway so this is bearable
            */
            usleep(100);
        }

    }
    PaUtil_EndCpuLoadMeasurement( &l_ptrStream->cpuLoadMeasurer,
                                  frames );
    return paNoError;
}


signed long PaPulseAudio_GetStreamReadAvailableBlock( PaStream * s )
{
    PaPulseAudio_Stream *l_ptrStream = (PaPulseAudio_Stream *) s;

    if( l_ptrStream->inStream == NULL )
    {
        return 0;    }

    return (PaUtil_GetRingBufferReadAvailable(&l_ptrStream->inputRing) /
            l_ptrStream->inputFrameSize);
}


signed long PaPulseAudio_GetStreamWriteAvailableBlock( PaStream * s )
{
    PaPulseAudio_Stream *l_ptrStream = (PaPulseAudio_Stream *) s;
    PaPulseAudio_HostApiRepresentation *l_ptrPulseAudioHostApi =
        l_ptrStream->hostapi;

    if( l_ptrStream->outStream == NULL )
    {
        return 0;
    }

    lock( l_ptrStream->mainloop );
    long l_lWritable = pa_stream_writable_size( l_ptrStream->outStream )  /
            l_ptrStream->outputFrameSize;
    unlock( l_ptrStream->mainloop );

    return l_lWritable;
}

static PaError RequestStop( PaPulseAudio_Stream * stream,
                     int abort )
{
    PaError result = paNoError;
    PaPulseAudio_HostApiRepresentation *l_ptrPulseAudioHostApi = stream->hostapi;
    pa_operation *l_ptrOperation = NULL;

    pa_threaded_mainloop_lock( l_ptrPulseAudioHostApi->mainloop );

    /* Wait for stream to be stopped */
    stream->isActive = 0;
    stream->isStopped = 1;

    /* Test if there is something that we can play */
    if( stream->outStream != NULL
        && pa_stream_get_state( stream->outStream ) == PA_STREAM_READY
        && !pa_stream_is_corked( stream->outStream )
        && !abort )
    {
       l_ptrOperation = pa_stream_cork( stream->outStream,
                                        1,
                                        success_cb,
                                        stream );

        while( pa_operation_get_state( l_ptrOperation ) == PA_OPERATION_RUNNING )
        {
            pa_threaded_mainloop_wait( l_ptrPulseAudioHostApi->mainloop );
        }

        pa_operation_unref( l_ptrOperation );

        l_ptrOperation = NULL;
    }

  error:
    pa_threaded_mainloop_unlock( l_ptrPulseAudioHostApi->mainloop );
    stream->isActive = 0;
    stream->isStopped = 1;

    return result;
}

PaError PaPulseAudio_StopStreamBlock( PaStream * s )
{
    return RequestStop( (PaPulseAudio_Stream *) s,
                        0 );
}


PaError PaPulseAudio_AbortStreamBlock( PaStream * s )
{
    return RequestStop( (PaPulseAudio_Stream *) s,
                        1 );
}
