#ifndef RG_WEBRTC_H
#define RG_WEBRTC_H
#ifdef __cplusplus
extern "C" {
#endif
#define RG_WEBRTC_MAX 2
int  webrtc_start(int cam, int http_port, void (*force_idr)(void));
void webrtc_stop(int cam);
void webrtc_feed(int cam, const unsigned char *frame, unsigned len);
int  webrtc_connected(int cam);
#ifdef __cplusplus
}
#endif
#endif
