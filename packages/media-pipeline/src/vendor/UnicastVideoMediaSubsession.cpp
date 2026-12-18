/*
 * UnicastVideoMediaSubsession.cpp
 *
 *  Created on: 2016年8月30日
 *      Author: liu
 */

#include "UnicastVideoMediaSubsession.h"
#include <iostream>
#include <string.h>
#include <errno.h>
#include "BasicUsageEnvironment.hh"
#include "H264VideoStreamDiscreteFramer.hh"
#include "H265VideoStreamDiscreteFramer.hh"
#include "H264VideoRTPSink.hh"
#include "H265VideoRTPSink.hh"
#include "TinySource.h"

using namespace std;

class BridgeSource: FramedSource {
  public:
    BridgeSource(UsageEnvironment &env, TinySource &tinySource);
    ~BridgeSource();
    TinySource& getTinySource() {
        return _tinySource;
    }

  private:
    virtual void doGetNextFrame();
    static void afterGettingFrame(void *clientData, unsigned frameSize, unsigned numTruncatedBytes, struct timeval presentationTime,
        unsigned durationInMicroseconds);
    void afterGettingFrame1(unsigned frameSize, unsigned numTruncatedBytes, struct timeval presentationTime, unsigned durationInMicroseconds);

  private:
    TinySource &_tinySource;
};

UnicastVideoMediaSubsession::UnicastVideoMediaSubsession(UsageEnvironment &env, TinySource &tinySource) :
    OnDemandServerMediaSubsession(env, true), _tinySource(tinySource), fCachedSDPLines(NULL) {
}

UnicastVideoMediaSubsession::~UnicastVideoMediaSubsession() {
  // _tinySource为外部创建，生命周期不归subsession管理
  delete[] fCachedSDPLines;
}

/* bench 2026-10-12: instant DESCRIBE — build the SDP ourselves from the
 * TinySource's cached SPS/PPS instead of the base class's dummy-sink
 * dance that blocks a full IDR interval (>= VLC's 5s RTSP timeout).
 * Falls back to the base implementation only if the cache is cold (the
 * first moments after process start, before the first IDR). */
static const char b64tab[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static std::string b64(const unsigned char *d, unsigned n) {
    std::string out;
    unsigned i = 0;
    while (i + 2 < n) {
        unsigned v = (d[i] << 16) | (d[i+1] << 8) | d[i+2];
        out += b64tab[(v >> 18) & 63]; out += b64tab[(v >> 12) & 63];
        out += b64tab[(v >> 6) & 63];  out += b64tab[v & 63];
        i += 3;
    }
    if (i + 1 == n) {
        unsigned v = d[i] << 16;
        out += b64tab[(v >> 18) & 63]; out += b64tab[(v >> 12) & 63];
        out += "==";
    } else if (i + 2 == n) {
        unsigned v = (d[i] << 16) | (d[i+1] << 8);
        out += b64tab[(v >> 18) & 63]; out += b64tab[(v >> 12) & 63];
        out += b64tab[(v >> 6) & 63];  out += '=';
    }
    return out;
}

char const *UnicastVideoMediaSubsession::sdpLines() {
    if (fCachedSDPLines == NULL) {
        std::string sps, pps;
        _tinySource.getSps(sps);
        _tinySource.getPps(pps);
        fprintf(stderr, "[sdpLines] sps=%zu pps=%zu\n", sps.size(), pps.size());
        if (sps.empty() || pps.empty() || sps.size() < 4) {
            /* cache cold: first client right after process start — the
             * base class (one-time wait) is the only correct source. */
            return OnDemandServerMediaSubsession::sdpLines();
        }
        char profileLevelId[8];
        snprintf(profileLevelId, sizeof(profileLevelId), "%02X%02X%02X",
                 sps[1], sps[2], sps[3]);
        std::string sprop = b64((const unsigned char *)sps.data(), sps.size())
                          + "," + b64((const unsigned char *)pps.data(), pps.size());
        char pt = 96 + trackNumber() - 1;
        char buf[512];
        snprintf(buf, sizeof(buf),
            "m=video 0 RTP/AVP %d\r\n"
            "b=AS:1024\r\n"
            "a=rtpmap:%d H264/90000\r\n"
            "a=fmtp:%d packetization-mode=1;profile-level-id=%s;sprop-parameter-sets=%s\r\n"
            "a=control:track%d\r\n",
            pt, pt, pt, profileLevelId, sprop.c_str(), trackNumber());
        fCachedSDPLines = strDup(buf);
    }
    return fCachedSDPLines;
}

UnicastVideoMediaSubsession *UnicastVideoMediaSubsession::createNew(UsageEnvironment &env, TinySource &source) {
  return new UnicastVideoMediaSubsession(env, source);
}

FramedSource *UnicastVideoMediaSubsession::createNewStreamSource(unsigned int clientSessionId, unsigned int &estBitrate) {
  estBitrate = 1024*1024;
  FramedSource *s = NULL;
  BridgeSource *source = new BridgeSource(envir(), _tinySource);
  if (_tinySource.getPayloadType() == TinySource::PayloadTypeH265) {
      s = H265VideoStreamDiscreteFramer::createNew(envir(), (FramedSource*)source);
  } else {
      s = H264VideoStreamDiscreteFramer::createNew(envir(), (FramedSource*)source);
  }

  return s;
}

RTPSink *UnicastVideoMediaSubsession::createNewRTPSink(Groupsock *rtpGroupsock, unsigned char rtspPayloadTypeIfDynamic, FramedSource *inputSource) {
#define DYNAMIC_PAYLOAD_TYPE 96
  MultiFramedRTPSink *sink = NULL;
  string sps, pps, vps;
  _tinySource.getSps(sps);
  _tinySource.getPps(pps);
  _tinySource.getVps(vps);
  switch (_tinySource.getPayloadType()) {
  case TinySource::PayloadTypeH264:
    sink = H264VideoRTPSink::createNew(envir(), rtpGroupsock, DYNAMIC_PAYLOAD_TYPE
            , (uint8_t*)sps.c_str(), sps.size()
            , (uint8_t*)pps.c_str(), pps.size());
    break;
  case TinySource::PayloadTypeH265:
    sink = H265VideoRTPSink::createNew(envir(), rtpGroupsock, DYNAMIC_PAYLOAD_TYPE
            , (uint8_t*)sps.c_str(), sps.size()
            , (uint8_t*)pps.c_str(), pps.size()
            , (uint8_t*)vps.c_str(), vps.size());
    break;
  default:
    sink = H264VideoRTPSink::createNew(envir(), rtpGroupsock, DYNAMIC_PAYLOAD_TYPE
            , (uint8_t*)sps.c_str(), sps.size()
            , (uint8_t*)pps.c_str(), pps.size());
    break;
  }

  sink->setOnSendErrorFunc([](void *clientData) {
	  MultiFramedRTPSink *s = (MultiFramedRTPSink*)clientData;
	  printf("send rtp data failed! msg:%s\n", strerror(errno));
  }, sink);

  sink->setComm(_tinySource.getComm());

  return sink;
#undef DYNAMIC_PAYLOAD_TYPE
}

/*
 *  BridgeSource class
 */
BridgeSource::BridgeSource(UsageEnvironment &env, TinySource &tinySource) :
    FramedSource(env), _tinySource(tinySource) {
    _tinySource.addRef();
}

BridgeSource::~BridgeSource() {
  _tinySource.minRef();
}

static void onClose(void *data) {
  std::cout << "TinySource is closed!  report by [" << __FUNCTION__ << "]" << std::endl;
}

void BridgeSource::afterGettingFrame(void *clientData, unsigned frameSize, unsigned numTruncatedBytes, struct timeval presentationTime,
    unsigned durationInMicroseconds) {
  BridgeSource *source = (BridgeSource *) clientData;
  source->afterGettingFrame1(frameSize, numTruncatedBytes, presentationTime, durationInMicroseconds);
}

void BridgeSource::afterGettingFrame1(unsigned frameSize, unsigned numTruncatedBytes, struct timeval presentationTime,
    unsigned durationInMicroseconds) {
  fFrameSize = frameSize;
  fNumTruncatedBytes = numTruncatedBytes;
  fPresentationTime = presentationTime;
  fDurationInMicroseconds = durationInMicroseconds;
  afterGetting(this);
}

void BridgeSource::doGetNextFrame() {
  _tinySource.getNextFrame(fTo, fMaxSize, (FramedSource::afterGettingFunc *) afterGettingFrame, this, onClose, NULL);
}
