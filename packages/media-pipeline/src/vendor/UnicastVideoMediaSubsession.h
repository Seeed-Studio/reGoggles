/*
* Copyright (c) 2019-2025 Allwinner Technology Co., Ltd. ALL rights reserved.
*
* Allwinner is a trademark of Allwinner Technology Co.,Ltd., registered in
* the the people's Republic of China and other countries.
* All Allwinner Technology Co.,Ltd. trademarks are used with permission.
*
* DISCLAIMER
* THIRD PARTY LICENCES MAY BE REQUIRED TO IMPLEMENT THE SOLUTION/PRODUCT.
* IF YOU NEED TO INTEGRATE THIRD PARTY’S TECHNOLOGY (SONY, DTS, DOLBY, AVS OR MPEGLA, ETC.)
* IN ALLWINNERS’SDK OR PRODUCTS, YOU SHALL BE SOLELY RESPONSIBLE TO OBTAIN
* ALL APPROPRIATELY REQUIRED THIRD PARTY LICENCES.
* ALLWINNER SHALL HAVE NO WARRANTY, INDEMNITY OR OTHER OBLIGATIONS WITH RESPECT TO MATTERS
* COVERED UNDER ANY REQUIRED THIRD PARTY LICENSE.
* YOU ARE SOLELY RESPONSIBLE FOR YOUR USAGE OF THIRD PARTY’S TECHNOLOGY.
*
*
* THIS SOFTWARE IS PROVIDED BY ALLWINNER"AS IS" AND TO THE MAXIMUM EXTENT
* PERMITTED BY LAW, ALLWINNER EXPRESSLY DISCLAIMS ALL WARRANTIES OF ANY KIND,
* WHETHER EXPRESS, IMPLIED OR STATUTORY, INCLUDING WITHOUT LIMITATION REGARDING
* THE TITLE, NON-INFRINGEMENT, ACCURACY, CONDITION, COMPLETENESS, PERFORMANCE
* OR MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE.
* IN NO EVENT SHALL ALLWINNER BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
* SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
* NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
* LOSS OF USE, DATA, OR PROFITS, OR BUSINESS INTERRUPTION)
* HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT,
* STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
* ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED
* OF THE POSSIBILITY OF SUCH DAMAGE.
*/
/*
 * UnicastVideoMediaSubsession.h
 *
 *  Created on: 2016年8月30日
 *      Author: liu
 */

#ifndef IPCPROGRAM_UnicastVideoMediaSubsession_H_
#define IPCPROGRAM_UnicastVideoMediaSubsession_H_

#include "OnDemandServerMediaSubsession.hh"

class TinySource; //forward
class UsageEnvironment;

class UnicastVideoMediaSubsession : public OnDemandServerMediaSubsession {
public:
    static UnicastVideoMediaSubsession *createNew(UsageEnvironment &env, TinySource &tinySource);
    virtual ~UnicastVideoMediaSubsession();

protected:
  virtual FramedSource* createNewStreamSource(unsigned clientSessionId,
                          unsigned& estBitrate);
  virtual RTPSink* createNewRTPSink(Groupsock* rtpGroupsock,
                    unsigned char rtpPayloadTypeIfDynamic,
                    FramedSource* inputSource) ;
  /* bench 2026-10-12: the base sdpLines() builds a dummy source+sink and
   * waits a full IDR interval (~5s) for in-band SPS/PPS — longer than
   * VLC's 5s RTSP request timeout, so rtsp:// DESCRIBE always races the
   * clock. This override answers DESCRIBE instantly from TinySource's
   * cached parameter sets (warm after the stream's first IDR). */
  virtual char const* sdpLines();

private:
    UnicastVideoMediaSubsession(UsageEnvironment &env, TinySource &tinySource);

private:
    TinySource &_tinySource;
    char *fCachedSDPLines; /* our own instant-SDP cache */
};

#endif /* IPCPROGRAM_UnicastVideoMediaSubsession_H_ */
