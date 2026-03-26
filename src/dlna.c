/*
 *  Copyright (C) 2024, mvpmc contributors
 *  http://www.mvpmc.org/
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA 02111-1307, USA.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <fcntl.h>
#include <netdb.h>
#include <time.h>

#include <mvp_widget.h>
#include <mvp_av.h>
#include <mvp_demux.h>

#include "mvpmc.h"
#include "dlna.h"

#define SSDP_ADDR       "239.255.255.250"
#define SSDP_PORT       1900
#define DLNA_MAX_URI    512
#define DLNA_RESP_SIZE  2048
#define DLNA_REQ_SIZE   4096
#define DLNA_UUID       "uuid:mvpmc-dlna-renderer-00001"
#define CACHE_MAX_AGE   1800
#define READVERTISE_SEC 900

static char dlna_transport_uri[DLNA_MAX_URI];
static dlna_transport_state_t dlna_transport_state = DLNA_STOPPED;
static int dlna_sock = -1;
static pthread_t dlna_thread_id;
static pthread_mutex_t dlna_mutex = PTHREAD_MUTEX_INITIALIZER;
static volatile int dlna_running = 0;
static char dlna_local_ip[64];

static int dlna_open(void);
static int dlna_read(char *buf, int len);
static int dlna_key(char key);
static int dlna_halt(void);

video_callback_t dlna_functions = {
	.open      = dlna_open,
	.read      = dlna_read,
	.read_dynb = NULL,
	.seek      = NULL,
	.size      = NULL,
	.notify    = NULL,
	.key       = dlna_key,
	.halt_stream = dlna_halt,
};

/*
 * UPnP XML descriptions (static const strings)
 */

static const char device_xml_fmt[] =
	"<?xml version=\"1.0\"?>\r\n"
	"<root xmlns=\"urn:schemas-upnp-org:device-1-0\">\r\n"
	"  <specVersion><major>1</major><minor>0</minor></specVersion>\r\n"
	"  <device>\r\n"
	"    <deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>\r\n"
	"    <friendlyName>" DLNA_FRIENDLY_NAME "</friendlyName>\r\n"
	"    <manufacturer>mvpmc</manufacturer>\r\n"
	"    <modelName>MediaMVP</modelName>\r\n"
	"    <modelDescription>mvpmc DLNA Media Renderer</modelDescription>\r\n"
	"    <UDN>" DLNA_UUID "</UDN>\r\n"
	"    <serviceList>\r\n"
	"      <service>\r\n"
	"        <serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType>\r\n"
	"        <serviceId>urn:upnp-org:serviceId:AVTransport</serviceId>\r\n"
	"        <SCPDURL>/AVTransport.xml</SCPDURL>\r\n"
	"        <controlURL>/AVTransport/control</controlURL>\r\n"
	"        <eventSubURL>/AVTransport/event</eventSubURL>\r\n"
	"      </service>\r\n"
	"      <service>\r\n"
	"        <serviceType>urn:schemas-upnp-org:service:RenderingControl:1</serviceType>\r\n"
	"        <serviceId>urn:upnp-org:serviceId:RenderingControl</serviceId>\r\n"
	"        <SCPDURL>/RenderingControl.xml</SCPDURL>\r\n"
	"        <controlURL>/RenderingControl/control</controlURL>\r\n"
	"        <eventSubURL>/RenderingControl/event</eventSubURL>\r\n"
	"      </service>\r\n"
	"      <service>\r\n"
	"        <serviceType>urn:schemas-upnp-org:service:ConnectionManager:1</serviceType>\r\n"
	"        <serviceId>urn:upnp-org:serviceId:ConnectionManager</serviceId>\r\n"
	"        <SCPDURL>/ConnectionManager.xml</SCPDURL>\r\n"
	"        <controlURL>/ConnectionManager/control</controlURL>\r\n"
	"        <eventSubURL>/ConnectionManager/event</eventSubURL>\r\n"
	"      </service>\r\n"
	"    </serviceList>\r\n"
	"  </device>\r\n"
	"</root>\r\n";

static const char avtransport_scpd[] =
	"<?xml version=\"1.0\"?>\r\n"
	"<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">\r\n"
	"  <specVersion><major>1</major><minor>0</minor></specVersion>\r\n"
	"  <actionList>\r\n"
	"    <action><name>SetAVTransportURI</name>\r\n"
	"      <argumentList>\r\n"
	"        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\r\n"
	"        <argument><name>CurrentURI</name><direction>in</direction><relatedStateVariable>AVTransportURI</relatedStateVariable></argument>\r\n"
	"        <argument><name>CurrentURIMetaData</name><direction>in</direction><relatedStateVariable>AVTransportURIMetaData</relatedStateVariable></argument>\r\n"
	"      </argumentList>\r\n"
	"    </action>\r\n"
	"    <action><name>Play</name>\r\n"
	"      <argumentList>\r\n"
	"        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\r\n"
	"        <argument><name>Speed</name><direction>in</direction><relatedStateVariable>TransportPlaySpeed</relatedStateVariable></argument>\r\n"
	"      </argumentList>\r\n"
	"    </action>\r\n"
	"    <action><name>Stop</name>\r\n"
	"      <argumentList>\r\n"
	"        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\r\n"
	"      </argumentList>\r\n"
	"    </action>\r\n"
	"    <action><name>Pause</name>\r\n"
	"      <argumentList>\r\n"
	"        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\r\n"
	"      </argumentList>\r\n"
	"    </action>\r\n"
	"    <action><name>GetTransportInfo</name>\r\n"
	"      <argumentList>\r\n"
	"        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\r\n"
	"        <argument><name>CurrentTransportState</name><direction>out</direction><relatedStateVariable>TransportState</relatedStateVariable></argument>\r\n"
	"        <argument><name>CurrentTransportStatus</name><direction>out</direction><relatedStateVariable>TransportStatus</relatedStateVariable></argument>\r\n"
	"        <argument><name>CurrentSpeed</name><direction>out</direction><relatedStateVariable>TransportPlaySpeed</relatedStateVariable></argument>\r\n"
	"      </argumentList>\r\n"
	"    </action>\r\n"
	"    <action><name>GetPositionInfo</name>\r\n"
	"      <argumentList>\r\n"
	"        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\r\n"
	"        <argument><name>Track</name><direction>out</direction><relatedStateVariable>CurrentTrack</relatedStateVariable></argument>\r\n"
	"        <argument><name>TrackDuration</name><direction>out</direction><relatedStateVariable>CurrentTrackDuration</relatedStateVariable></argument>\r\n"
	"        <argument><name>TrackMetaData</name><direction>out</direction><relatedStateVariable>CurrentTrackMetaData</relatedStateVariable></argument>\r\n"
	"        <argument><name>TrackURI</name><direction>out</direction><relatedStateVariable>CurrentTrackURI</relatedStateVariable></argument>\r\n"
	"        <argument><name>RelTime</name><direction>out</direction><relatedStateVariable>RelativeTimePosition</relatedStateVariable></argument>\r\n"
	"        <argument><name>AbsTime</name><direction>out</direction><relatedStateVariable>AbsoluteTimePosition</relatedStateVariable></argument>\r\n"
	"        <argument><name>RelCount</name><direction>out</direction><relatedStateVariable>RelativeCounterPosition</relatedStateVariable></argument>\r\n"
	"        <argument><name>AbsCount</name><direction>out</direction><relatedStateVariable>AbsoluteCounterPosition</relatedStateVariable></argument>\r\n"
	"      </argumentList>\r\n"
	"    </action>\r\n"
	"  </actionList>\r\n"
	"  <serviceStateTable>\r\n"
	"    <stateVariable sendEvents=\"no\"><name>TransportState</name><dataType>string</dataType></stateVariable>\r\n"
	"    <stateVariable sendEvents=\"no\"><name>TransportStatus</name><dataType>string</dataType></stateVariable>\r\n"
	"    <stateVariable sendEvents=\"no\"><name>TransportPlaySpeed</name><dataType>string</dataType></stateVariable>\r\n"
	"    <stateVariable sendEvents=\"no\"><name>AVTransportURI</name><dataType>string</dataType></stateVariable>\r\n"
	"    <stateVariable sendEvents=\"no\"><name>AVTransportURIMetaData</name><dataType>string</dataType></stateVariable>\r\n"
	"    <stateVariable sendEvents=\"no\"><name>CurrentTrack</name><dataType>ui4</dataType></stateVariable>\r\n"
	"    <stateVariable sendEvents=\"no\"><name>CurrentTrackDuration</name><dataType>string</dataType></stateVariable>\r\n"
	"    <stateVariable sendEvents=\"no\"><name>CurrentTrackMetaData</name><dataType>string</dataType></stateVariable>\r\n"
	"    <stateVariable sendEvents=\"no\"><name>CurrentTrackURI</name><dataType>string</dataType></stateVariable>\r\n"
	"    <stateVariable sendEvents=\"no\"><name>RelativeTimePosition</name><dataType>string</dataType></stateVariable>\r\n"
	"    <stateVariable sendEvents=\"no\"><name>AbsoluteTimePosition</name><dataType>string</dataType></stateVariable>\r\n"
	"    <stateVariable sendEvents=\"no\"><name>RelativeCounterPosition</name><dataType>i4</dataType></stateVariable>\r\n"
	"    <stateVariable sendEvents=\"no\"><name>AbsoluteCounterPosition</name><dataType>i4</dataType></stateVariable>\r\n"
	"    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_InstanceID</name><dataType>ui4</dataType></stateVariable>\r\n"
	"  </serviceStateTable>\r\n"
	"</scpd>\r\n";

static const char rendering_scpd[] =
	"<?xml version=\"1.0\"?>\r\n"
	"<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">\r\n"
	"  <specVersion><major>1</major><minor>0</minor></specVersion>\r\n"
	"  <actionList>\r\n"
	"    <action><name>SetVolume</name>\r\n"
	"      <argumentList>\r\n"
	"        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\r\n"
	"        <argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>\r\n"
	"        <argument><name>DesiredVolume</name><direction>in</direction><relatedStateVariable>Volume</relatedStateVariable></argument>\r\n"
	"      </argumentList>\r\n"
	"    </action>\r\n"
	"    <action><name>GetVolume</name>\r\n"
	"      <argumentList>\r\n"
	"        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\r\n"
	"        <argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>\r\n"
	"        <argument><name>CurrentVolume</name><direction>out</direction><relatedStateVariable>Volume</relatedStateVariable></argument>\r\n"
	"      </argumentList>\r\n"
	"    </action>\r\n"
	"    <action><name>SetMute</name>\r\n"
	"      <argumentList>\r\n"
	"        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\r\n"
	"        <argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>\r\n"
	"        <argument><name>DesiredMute</name><direction>in</direction><relatedStateVariable>Mute</relatedStateVariable></argument>\r\n"
	"      </argumentList>\r\n"
	"    </action>\r\n"
	"    <action><name>GetMute</name>\r\n"
	"      <argumentList>\r\n"
	"        <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>\r\n"
	"        <argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>\r\n"
	"        <argument><name>CurrentMute</name><direction>out</direction><relatedStateVariable>Mute</relatedStateVariable></argument>\r\n"
	"      </argumentList>\r\n"
	"    </action>\r\n"
	"  </actionList>\r\n"
	"  <serviceStateTable>\r\n"
	"    <stateVariable sendEvents=\"no\"><name>Volume</name><dataType>ui2</dataType><allowedValueRange><minimum>0</minimum><maximum>100</maximum></allowedValueRange></stateVariable>\r\n"
	"    <stateVariable sendEvents=\"no\"><name>Mute</name><dataType>boolean</dataType></stateVariable>\r\n"
	"    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_InstanceID</name><dataType>ui4</dataType></stateVariable>\r\n"
	"    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_Channel</name><dataType>string</dataType></stateVariable>\r\n"
	"  </serviceStateTable>\r\n"
	"</scpd>\r\n";

static const char connmgr_scpd[] =
	"<?xml version=\"1.0\"?>\r\n"
	"<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">\r\n"
	"  <specVersion><major>1</major><minor>0</minor></specVersion>\r\n"
	"  <actionList>\r\n"
	"    <action><name>GetProtocolInfo</name>\r\n"
	"      <argumentList>\r\n"
	"        <argument><name>Source</name><direction>out</direction><relatedStateVariable>SourceProtocolInfo</relatedStateVariable></argument>\r\n"
	"        <argument><name>Sink</name><direction>out</direction><relatedStateVariable>SinkProtocolInfo</relatedStateVariable></argument>\r\n"
	"      </argumentList>\r\n"
	"    </action>\r\n"
	"  </actionList>\r\n"
	"  <serviceStateTable>\r\n"
	"    <stateVariable sendEvents=\"no\"><name>SourceProtocolInfo</name><dataType>string</dataType></stateVariable>\r\n"
	"    <stateVariable sendEvents=\"no\"><name>SinkProtocolInfo</name><dataType>string</dataType></stateVariable>\r\n"
	"  </serviceStateTable>\r\n"
	"</scpd>\r\n";

static const char dlna_protocol_info[] =
	"http-get:*:video/mpeg:DLNA.ORG_PN=MPEG_PS_NTSC;DLNA.ORG_OP=01;DLNA.ORG_FLAGS=01700000000000000000000000000000,"
	"http-get:*:video/mpeg:DLNA.ORG_PN=MPEG_PS_PAL;DLNA.ORG_OP=01;DLNA.ORG_FLAGS=01700000000000000000000000000000,"
	"http-get:*:video/vnd.dlna.mpeg-tts:DLNA.ORG_PN=MPEG_TS_SD_NA;DLNA.ORG_OP=01,"
	"http-get:*:video/vnd.dlna.mpeg-tts:DLNA.ORG_PN=MPEG_TS_SD_EU;DLNA.ORG_OP=01,"
	"http-get:*:audio/mpeg:DLNA.ORG_PN=MP3;DLNA.ORG_OP=01";

/*
 * Get local IP address (same pattern as emulate.c)
 */
static int
dlna_get_local_ip(char *buf, int buflen)
{
	struct ifreq ifr;
	struct sockaddr_in *sin;
	int s;
	char iface[8];

	snprintf(iface, sizeof(iface), "eth%d", wireless);

	if ((s = socket(AF_INET, SOCK_DGRAM, 0)) < 0)
		return -1;

	memset(&ifr, 0, sizeof(ifr));
	strncpy(ifr.ifr_name, iface, IFNAMSIZ - 1);

	if (ioctl(s, SIOCGIFADDR, &ifr) < 0) {
		close(s);
		/* Fallback: try localhost for host builds */
		strncpy(buf, "127.0.0.1", buflen - 1);
		buf[buflen - 1] = '\0';
		return 0;
	}
	close(s);

	sin = (struct sockaddr_in *)&ifr.ifr_addr;
	strncpy(buf, inet_ntoa(sin->sin_addr), buflen - 1);
	buf[buflen - 1] = '\0';
	return 0;
}

/*
 * SSDP advertisement
 */
static int
dlna_ssdp_send_notify(int sock, const char *nt, const char *nts)
{
	char buf[512];
	struct sockaddr_in dest;
	int n;

	memset(&dest, 0, sizeof(dest));
	dest.sin_family = AF_INET;
	dest.sin_port = htons(SSDP_PORT);
	inet_aton(SSDP_ADDR, &dest.sin_addr);

	n = snprintf(buf, sizeof(buf),
		"NOTIFY * HTTP/1.1\r\n"
		"HOST: " SSDP_ADDR ":%d\r\n"
		"CACHE-CONTROL: max-age=%d\r\n"
		"LOCATION: http://%s:%d/device.xml\r\n"
		"NT: %s\r\n"
		"NTS: %s\r\n"
		"SERVER: Linux/2.4 UPnP/1.0 mvpmc/1.0\r\n"
		"USN: %s%s%s\r\n"
		"\r\n",
		SSDP_PORT, CACHE_MAX_AGE,
		dlna_local_ip, DLNA_HTTP_PORT,
		nt, nts,
		DLNA_UUID,
		strcmp(nt, DLNA_UUID) == 0 ? "" : "::",
		strcmp(nt, DLNA_UUID) == 0 ? "" : nt);

	if (n < 0 || n >= (int)sizeof(buf))
		return -1;

	return sendto(sock, buf, n, 0,
		      (struct sockaddr *)&dest, sizeof(dest));
}

static void
dlna_ssdp_advertise(int sock)
{
	int i;

	for (i = 0; i < 3; i++) {
		dlna_ssdp_send_notify(sock, "upnp:rootdevice", "ssdp:alive");
		dlna_ssdp_send_notify(sock, DLNA_UUID, "ssdp:alive");
		dlna_ssdp_send_notify(sock,
			"urn:schemas-upnp-org:device:MediaRenderer:1",
			"ssdp:alive");
		dlna_ssdp_send_notify(sock,
			"urn:schemas-upnp-org:service:AVTransport:1",
			"ssdp:alive");
		dlna_ssdp_send_notify(sock,
			"urn:schemas-upnp-org:service:RenderingControl:1",
			"ssdp:alive");
		dlna_ssdp_send_notify(sock,
			"urn:schemas-upnp-org:service:ConnectionManager:1",
			"ssdp:alive");
		if (i < 2)
			usleep(100000);
	}
}

static void
dlna_ssdp_byebye(int sock)
{
	dlna_ssdp_send_notify(sock, "upnp:rootdevice", "ssdp:byebye");
	dlna_ssdp_send_notify(sock, DLNA_UUID, "ssdp:byebye");
	dlna_ssdp_send_notify(sock,
		"urn:schemas-upnp-org:device:MediaRenderer:1",
		"ssdp:byebye");
}

/*
 * Handle M-SEARCH requests
 */
static void
dlna_ssdp_respond(int sock, struct sockaddr_in *from, const char *st)
{
	char buf[512];
	int n;

	n = snprintf(buf, sizeof(buf),
		"HTTP/1.1 200 OK\r\n"
		"CACHE-CONTROL: max-age=%d\r\n"
		"LOCATION: http://%s:%d/device.xml\r\n"
		"ST: %s\r\n"
		"USN: %s%s%s\r\n"
		"SERVER: Linux/2.4 UPnP/1.0 mvpmc/1.0\r\n"
		"EXT:\r\n"
		"\r\n",
		CACHE_MAX_AGE,
		dlna_local_ip, DLNA_HTTP_PORT,
		st,
		DLNA_UUID,
		strcmp(st, DLNA_UUID) == 0 ? "" : "::",
		strcmp(st, DLNA_UUID) == 0 ? "" : st);

	if (n > 0 && n < (int)sizeof(buf))
		sendto(sock, buf, n, 0,
		       (struct sockaddr *)from, sizeof(*from));
}

static void
dlna_handle_msearch(int sock, char *buf, int len, struct sockaddr_in *from)
{
	char *st;

	if (strncmp(buf, "M-SEARCH", 8) != 0)
		return;

	st = strstr(buf, "ST:");
	if (st == NULL)
		st = strstr(buf, "st:");
	if (st == NULL)
		return;

	st += 3;
	while (*st == ' ')
		st++;

	if (strncmp(st, "ssdp:all", 8) == 0 ||
	    strncmp(st, "upnp:rootdevice", 15) == 0) {
		dlna_ssdp_respond(sock, from, "upnp:rootdevice");
		dlna_ssdp_respond(sock, from,
			"urn:schemas-upnp-org:device:MediaRenderer:1");
	} else if (strncmp(st,
		"urn:schemas-upnp-org:device:MediaRenderer", 42) == 0) {
		dlna_ssdp_respond(sock, from,
			"urn:schemas-upnp-org:device:MediaRenderer:1");
	} else if (strncmp(st,
		"urn:schemas-upnp-org:service:AVTransport", 40) == 0) {
		dlna_ssdp_respond(sock, from,
			"urn:schemas-upnp-org:service:AVTransport:1");
	} else if (strncmp(st,
		"urn:schemas-upnp-org:service:RenderingControl", 46) == 0) {
		dlna_ssdp_respond(sock, from,
			"urn:schemas-upnp-org:service:RenderingControl:1");
	} else if (strncmp(st,
		"urn:schemas-upnp-org:service:ConnectionManager", 47) == 0) {
		dlna_ssdp_respond(sock, from,
			"urn:schemas-upnp-org:service:ConnectionManager:1");
	} else if (strncmp(st, DLNA_UUID, strlen(DLNA_UUID)) == 0) {
		dlna_ssdp_respond(sock, from, DLNA_UUID);
	}
}

/*
 * HTTP server helpers
 */
static void
dlna_send_http_response(int client_fd, const char *content_type,
			const char *body, int body_len)
{
	char header[256];
	int n;

	n = snprintf(header, sizeof(header),
		"HTTP/1.1 200 OK\r\n"
		"Content-Type: %s\r\n"
		"Content-Length: %d\r\n"
		"Connection: close\r\n"
		"\r\n",
		content_type, body_len);

	send(client_fd, header, n, 0);
	send(client_fd, body, body_len, 0);
}

static void
dlna_send_soap_response(int client_fd, const char *service,
			const char *action, const char *body_inner)
{
	char resp[DLNA_RESP_SIZE];
	int n;

	n = snprintf(resp, sizeof(resp),
		"<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\""
		" s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
		"<s:Body>"
		"<u:%sResponse xmlns:u=\"urn:schemas-upnp-org:service:%s:1\">"
		"%s"
		"</u:%sResponse>"
		"</s:Body>"
		"</s:Envelope>",
		action, service, body_inner, action);

	dlna_send_http_response(client_fd, "text/xml; charset=\"utf-8\"",
				resp, n);
}

/*
 * HTTP client for media fetch
 */
static int
dlna_stream_connect(const char *uri)
{
	char host[256], path[512];
	int port = 80;
	struct hostent *he;
	struct sockaddr_in addr;
	int s, n;
	char req[1024];
	char line[1024];
	FILE *stream;
	int option;

	if (strncmp(uri, "http://", 7) != 0)
		return -1;

	/* Parse URI */
	path[0] = '/';
	path[1] = '\0';
	if (sscanf(uri + 7, "%255[^:/]:%d%511s", host, &port, path) < 1) {
		if (sscanf(uri + 7, "%255[^/]%511s", host, path) < 1)
			return -1;
	}

	he = gethostbyname(host);
	if (he == NULL)
		return -1;

	s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0)
		return -1;

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	memcpy(&addr.sin_addr, he->h_addr, he->h_length);

	if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		close(s);
		return -1;
	}

	n = snprintf(req, sizeof(req),
		"GET %s HTTP/1.1\r\n"
		"Host: %s:%d\r\n"
		"Connection: close\r\n"
		"Accept: */*\r\n"
		"\r\n",
		path, host, port);

	if (send(s, req, n, 0) != n) {
		close(s);
		return -1;
	}

	/* Read response headers */
	stream = fdopen(dup(s), "rb");
	if (stream == NULL) {
		close(s);
		return -1;
	}
	setbuf(stream, NULL);

	/* Read status line */
	if (fgets(line, sizeof(line), stream) == NULL) {
		fclose(stream);
		close(s);
		return -1;
	}

	if (strstr(line, "200") == NULL) {
		printf("DLNA: stream HTTP error: %s", line);
		fclose(stream);
		close(s);
		return -1;
	}

	/* Skip remaining headers */
	while (fgets(line, sizeof(line), stream) != NULL) {
		if (line[0] == '\r' || line[0] == '\n')
			break;
	}

	fclose(stream);

	/* Set non-blocking with large receive buffer */
	if (fcntl(s, F_SETFL, O_NONBLOCK) != 0)
		printf("DLNA: nonblock fcntl failed\n");

	option = 65534;
	setsockopt(s, SOL_SOCKET, SO_RCVBUF, &option, sizeof(option));

	return s;
}

/*
 * SOAP action parsing and dispatch (minimal SAX-style)
 */

/* Extract a value between <tag>value</tag> from buf */
static int
dlna_extract_xml_value(const char *buf, const char *tag,
		       char *out, int outlen)
{
	char opentag[128], closetag[128];
	const char *start, *end;

	snprintf(opentag, sizeof(opentag), "<%s>", tag);
	snprintf(closetag, sizeof(closetag), "</%s>", tag);

	start = strstr(buf, opentag);
	if (start == NULL) {
		/* Try case-insensitive search with namespace prefix */
		return -1;
	}
	start += strlen(opentag);

	end = strstr(start, closetag);
	if (end == NULL)
		return -1;

	if ((end - start) >= outlen)
		return -1;

	memcpy(out, start, end - start);
	out[end - start] = '\0';
	return 0;
}

/* Find the SOAP action name from the body */
static int
dlna_get_soap_action(const char *body, char *action, int actlen)
{
	const char *p;
	const char *end;
	int len;

	/* Look for <u:ActionName or <ActionName in the body */
	p = strstr(body, "<u:");
	if (p == NULL)
		p = strstr(body, "<U:");
	if (p == NULL)
		return -1;

	p += 3; /* skip "<u:" */
	end = p;
	while (*end && *end != '>' && *end != ' ' && *end != '/')
		end++;

	len = end - p;
	if (len >= actlen || len <= 0)
		return -1;

	memcpy(action, p, len);
	action[len] = '\0';
	return 0;
}

static const char *
dlna_transport_state_str(dlna_transport_state_t state)
{
	switch (state) {
	case DLNA_PLAYING: return "PLAYING";
	case DLNA_PAUSED:  return "PAUSED_PLAYBACK";
	default:           return "STOPPED";
	}
}

static void
dlna_handle_avtransport(int client_fd, const char *body)
{
	char action[64];
	char inner[DLNA_RESP_SIZE];

	if (dlna_get_soap_action(body, action, sizeof(action)) < 0) {
		printf("DLNA: failed to parse SOAP action\n");
		return;
	}

	printf("DLNA: AVTransport action: %s\n", action);

	if (strcmp(action, "SetAVTransportURI") == 0) {
		char uri[DLNA_MAX_URI];

		if (dlna_extract_xml_value(body, "CurrentURI",
					   uri, sizeof(uri)) == 0) {
			pthread_mutex_lock(&dlna_mutex);
			strncpy(dlna_transport_uri, uri,
				sizeof(dlna_transport_uri) - 1);
			dlna_transport_uri[sizeof(dlna_transport_uri) - 1] = '\0';
			pthread_mutex_unlock(&dlna_mutex);
			printf("DLNA: URI set to: %s\n", uri);
		}
		dlna_send_soap_response(client_fd, "AVTransport",
					"SetAVTransportURI", "");

	} else if (strcmp(action, "Play") == 0) {
		pthread_mutex_lock(&dlna_mutex);
		if (dlna_transport_state == DLNA_PAUSED) {
			dlna_transport_state = DLNA_PLAYING;
			pthread_mutex_unlock(&dlna_mutex);
			av_pause();
		} else {
			dlna_transport_state = DLNA_PLAYING;
			pthread_mutex_unlock(&dlna_mutex);
			video_functions = &dlna_functions;
			switch_hw_state(MVPMC_STATE_DLNA);
			video_play(NULL);
		}
		dlna_send_soap_response(client_fd, "AVTransport",
					"Play", "");

	} else if (strcmp(action, "Stop") == 0) {
		pthread_mutex_lock(&dlna_mutex);
		dlna_transport_state = DLNA_STOPPED;
		pthread_mutex_unlock(&dlna_mutex);
		video_clear();
		dlna_send_soap_response(client_fd, "AVTransport",
					"Stop", "");

	} else if (strcmp(action, "Pause") == 0) {
		pthread_mutex_lock(&dlna_mutex);
		dlna_transport_state = DLNA_PAUSED;
		pthread_mutex_unlock(&dlna_mutex);
		av_pause();
		dlna_send_soap_response(client_fd, "AVTransport",
					"Pause", "");

	} else if (strcmp(action, "GetTransportInfo") == 0) {
		pthread_mutex_lock(&dlna_mutex);
		snprintf(inner, sizeof(inner),
			"<CurrentTransportState>%s</CurrentTransportState>"
			"<CurrentTransportStatus>OK</CurrentTransportStatus>"
			"<CurrentSpeed>1</CurrentSpeed>",
			dlna_transport_state_str(dlna_transport_state));
		pthread_mutex_unlock(&dlna_mutex);
		dlna_send_soap_response(client_fd, "AVTransport",
					"GetTransportInfo", inner);

	} else if (strcmp(action, "GetPositionInfo") == 0) {
		av_stc_t stc;

		av_current_stc(&stc);
		pthread_mutex_lock(&dlna_mutex);
		snprintf(inner, sizeof(inner),
			"<Track>1</Track>"
			"<TrackDuration>00:00:00</TrackDuration>"
			"<TrackMetaData></TrackMetaData>"
			"<TrackURI>%s</TrackURI>"
			"<RelTime>%02d:%02d:%02d</RelTime>"
			"<AbsTime>%02d:%02d:%02d</AbsTime>"
			"<RelCount>0</RelCount>"
			"<AbsCount>0</AbsCount>",
			dlna_transport_uri,
			stc.hour, stc.minute, stc.second,
			stc.hour, stc.minute, stc.second);
		pthread_mutex_unlock(&dlna_mutex);
		dlna_send_soap_response(client_fd, "AVTransport",
					"GetPositionInfo", inner);
	}
}

static void
dlna_handle_rendering(int client_fd, const char *body)
{
	char action[64];
	char inner[256];

	if (dlna_get_soap_action(body, action, sizeof(action)) < 0)
		return;

	printf("DLNA: RenderingControl action: %s\n", action);

	if (strcmp(action, "SetVolume") == 0) {
		char vol_str[16];

		if (dlna_extract_xml_value(body, "DesiredVolume",
					   vol_str, sizeof(vol_str)) == 0) {
			int vol = atoi(vol_str);
			/* mvpmc volume: 0=max, -40=min; DLNA: 0-100 */
			int mvp_vol = -(40 - (vol * 40 / 100));
			av_set_volume(mvp_vol);
		}
		dlna_send_soap_response(client_fd, "RenderingControl",
					"SetVolume", "");

	} else if (strcmp(action, "GetVolume") == 0) {
		int vol = volume;
		int dlna_vol = ((vol + 40) * 100) / 40;

		if (dlna_vol < 0) dlna_vol = 0;
		if (dlna_vol > 100) dlna_vol = 100;
		snprintf(inner, sizeof(inner),
			 "<CurrentVolume>%d</CurrentVolume>", dlna_vol);
		dlna_send_soap_response(client_fd, "RenderingControl",
					"GetVolume", inner);

	} else if (strcmp(action, "SetMute") == 0) {
		char mute_str[16];

		if (dlna_extract_xml_value(body, "DesiredMute",
					   mute_str, sizeof(mute_str)) == 0) {
			int mute = atoi(mute_str);
			av_set_mute(mute);
		}
		dlna_send_soap_response(client_fd, "RenderingControl",
					"SetMute", "");

	} else if (strcmp(action, "GetMute") == 0) {
		av_state_t state;
		int muted = 0;

		if (av_get_state(&state) == 0)
			muted = state.mute;
		snprintf(inner, sizeof(inner),
			 "<CurrentMute>%d</CurrentMute>", muted);
		dlna_send_soap_response(client_fd, "RenderingControl",
					"GetMute", inner);
	}
}

static void
dlna_handle_connmgr(int client_fd, const char *body)
{
	char action[64];
	char inner[1024];

	if (dlna_get_soap_action(body, action, sizeof(action)) < 0)
		return;

	printf("DLNA: ConnectionManager action: %s\n", action);

	if (strcmp(action, "GetProtocolInfo") == 0) {
		snprintf(inner, sizeof(inner),
			"<Source></Source>"
			"<Sink>%s</Sink>",
			dlna_protocol_info);
		dlna_send_soap_response(client_fd, "ConnectionManager",
					"GetProtocolInfo", inner);
	}
}

/*
 * HTTP request handler
 */
static void
dlna_handle_http_request(int client_fd)
{
	char req[DLNA_REQ_SIZE];
	int n, total = 0;
	char *method, *path, *body = NULL;
	struct timeval tv;
	int content_length = 0;
	char *cl;

	tv.tv_sec = 2;
	tv.tv_usec = 0;
	setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	/* Read request */
	while (total < (int)sizeof(req) - 1) {
		n = recv(client_fd, req + total, sizeof(req) - 1 - total, 0);
		if (n <= 0)
			break;
		total += n;
		req[total] = '\0';

		/* Check if we have the full headers */
		if (strstr(req, "\r\n\r\n") != NULL) {
			/* Check Content-Length for POST */
			cl = strstr(req, "Content-Length:");
			if (cl == NULL)
				cl = strstr(req, "content-length:");
			if (cl != NULL) {
				char *hdr_end;
				int header_len, body_received;

				content_length = atoi(cl + 15);
				hdr_end = strstr(req, "\r\n\r\n");
				header_len = (hdr_end + 4) - req;
				body_received = total - header_len;
				while (body_received < content_length &&
				       total < (int)sizeof(req) - 1) {
					n = recv(client_fd, req + total,
						 sizeof(req) - 1 - total, 0);
					if (n <= 0)
						break;
					total += n;
					body_received += n;
				}
				req[total] = '\0';
			}
			break;
		}
	}

	if (total <= 0) {
		close(client_fd);
		return;
	}

	/* Save body pointer before modifying buffer */
	body = strstr(req, "\r\n\r\n");
	if (body != NULL)
		body += 4;

	method = req;
	path = strchr(req, ' ');
	if (path == NULL) {
		close(client_fd);
		return;
	}
	*path = '\0';
	path++;
	/* Null-terminate the path at the next space */
	{
		char *end = strchr(path, ' ');
		if (end)
			*end = '\0';
	}

	printf("DLNA: %s %s\n", method, path);

	if (strcmp(method, "GET") == 0) {
		if (strcmp(path, "/device.xml") == 0) {
			dlna_send_http_response(client_fd, "text/xml",
				device_xml_fmt, strlen(device_xml_fmt));
		} else if (strcmp(path, "/AVTransport.xml") == 0) {
			dlna_send_http_response(client_fd, "text/xml",
				avtransport_scpd, strlen(avtransport_scpd));
		} else if (strcmp(path, "/RenderingControl.xml") == 0) {
			dlna_send_http_response(client_fd, "text/xml",
				rendering_scpd, strlen(rendering_scpd));
		} else if (strcmp(path, "/ConnectionManager.xml") == 0) {
			dlna_send_http_response(client_fd, "text/xml",
				connmgr_scpd, strlen(connmgr_scpd));
		} else {
			const char *not_found = "HTTP/1.1 404 Not Found\r\n"
						"Content-Length: 0\r\n\r\n";
			send(client_fd, not_found, strlen(not_found), 0);
		}
	} else if (strcmp(method, "POST") == 0) {
		if (body != NULL) {
			if (strcmp(path, "/AVTransport/control") == 0) {
				dlna_handle_avtransport(client_fd, body);
			} else if (strcmp(path, "/RenderingControl/control") == 0) {
				dlna_handle_rendering(client_fd, body);
			} else if (strcmp(path, "/ConnectionManager/control") == 0) {
				dlna_handle_connmgr(client_fd, body);
			}
		}
	}

	close(client_fd);
}

/*
 * Service thread
 */
static void *
dlna_service_thread(void *arg)
{
	int ssdp_send, ssdp_recv, http_listen;
	struct sockaddr_in ssdp_addr, http_addr, recv_addr;
	struct ip_mreq mreq;
	int optval = 1;
	fd_set fds;
	struct timeval tv;
	time_t last_advert;
	int maxfd, n;

	(void)arg;

	printf("DLNA: service thread started (pid %d)\n", getpid());

	/* Get local IP */
	if (dlna_get_local_ip(dlna_local_ip, sizeof(dlna_local_ip)) < 0) {
		printf("DLNA: failed to get local IP\n");
		return NULL;
	}
	printf("DLNA: local IP: %s\n", dlna_local_ip);

	/* SSDP send socket */
	ssdp_send = socket(AF_INET, SOCK_DGRAM, 0);
	if (ssdp_send < 0) {
		perror("DLNA: ssdp send socket");
		return NULL;
	}
	setsockopt(ssdp_send, SOL_SOCKET, SO_REUSEADDR,
		   &optval, sizeof(optval));
	{
		unsigned char ttl = 4;
		setsockopt(ssdp_send, IPPROTO_IP, IP_MULTICAST_TTL,
			   &ttl, sizeof(ttl));
	}

	/* SSDP receive socket */
	ssdp_recv = socket(AF_INET, SOCK_DGRAM, 0);
	if (ssdp_recv < 0) {
		perror("DLNA: ssdp recv socket");
		close(ssdp_send);
		return NULL;
	}
	setsockopt(ssdp_recv, SOL_SOCKET, SO_REUSEADDR,
		   &optval, sizeof(optval));
#ifdef SO_REUSEPORT
	setsockopt(ssdp_recv, SOL_SOCKET, SO_REUSEPORT,
		   &optval, sizeof(optval));
#endif

	memset(&ssdp_addr, 0, sizeof(ssdp_addr));
	ssdp_addr.sin_family = AF_INET;
	ssdp_addr.sin_port = htons(SSDP_PORT);
	ssdp_addr.sin_addr.s_addr = htonl(INADDR_ANY);

	if (bind(ssdp_recv, (struct sockaddr *)&ssdp_addr,
		 sizeof(ssdp_addr)) < 0) {
		perror("DLNA: ssdp bind");
		close(ssdp_send);
		close(ssdp_recv);
		return NULL;
	}

	memset(&mreq, 0, sizeof(mreq));
	inet_aton(SSDP_ADDR, &mreq.imr_multiaddr);
	mreq.imr_interface.s_addr = htonl(INADDR_ANY);
	setsockopt(ssdp_recv, IPPROTO_IP, IP_ADD_MEMBERSHIP,
		   &mreq, sizeof(mreq));

	/* HTTP listen socket */
	http_listen = socket(AF_INET, SOCK_STREAM, 0);
	if (http_listen < 0) {
		perror("DLNA: http socket");
		close(ssdp_send);
		close(ssdp_recv);
		return NULL;
	}
	setsockopt(http_listen, SOL_SOCKET, SO_REUSEADDR,
		   &optval, sizeof(optval));

	memset(&http_addr, 0, sizeof(http_addr));
	http_addr.sin_family = AF_INET;
	http_addr.sin_port = htons(DLNA_HTTP_PORT);
	http_addr.sin_addr.s_addr = htonl(INADDR_ANY);

	if (bind(http_listen, (struct sockaddr *)&http_addr,
		 sizeof(http_addr)) < 0) {
		perror("DLNA: http bind");
		close(ssdp_send);
		close(ssdp_recv);
		close(http_listen);
		return NULL;
	}

	if (listen(http_listen, 4) < 0) {
		perror("DLNA: http listen");
		close(ssdp_send);
		close(ssdp_recv);
		close(http_listen);
		return NULL;
	}

	printf("DLNA: listening on port %d\n", DLNA_HTTP_PORT);

	/* Initial advertisement */
	dlna_ssdp_advertise(ssdp_send);
	last_advert = time(NULL);

	/* Main select loop */
	while (dlna_running) {
		FD_ZERO(&fds);
		FD_SET(ssdp_recv, &fds);
		FD_SET(http_listen, &fds);

		maxfd = ssdp_recv > http_listen ? ssdp_recv : http_listen;

		tv.tv_sec = 5;
		tv.tv_usec = 0;

		if (select(maxfd + 1, &fds, NULL, NULL, &tv) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}

		/* SSDP multicast receive */
		if (FD_ISSET(ssdp_recv, &fds)) {
			char buf[1024];
			socklen_t addrlen = sizeof(recv_addr);

			n = recvfrom(ssdp_recv, buf, sizeof(buf) - 1, 0,
				     (struct sockaddr *)&recv_addr, &addrlen);
			if (n > 0) {
				buf[n] = '\0';
				dlna_handle_msearch(ssdp_send, buf, n,
						    &recv_addr);
			}
		}

		/* HTTP connections */
		if (FD_ISSET(http_listen, &fds)) {
			int client_fd;
			struct sockaddr_in client_addr;
			socklen_t client_len = sizeof(client_addr);

			client_fd = accept(http_listen,
					   (struct sockaddr *)&client_addr,
					   &client_len);
			if (client_fd >= 0) {
				dlna_handle_http_request(client_fd);
			}
		}

		/* Re-advertise on timer */
		if ((time(NULL) - last_advert) >= READVERTISE_SEC) {
			dlna_ssdp_advertise(ssdp_send);
			last_advert = time(NULL);
		}
	}

	/* Shutdown */
	dlna_ssdp_byebye(ssdp_send);

	close(http_listen);
	close(ssdp_recv);
	close(ssdp_send);

	printf("DLNA: service thread stopped\n");
	return NULL;
}

/*
 * video_callback_t implementation
 */
static int
dlna_open(void)
{
	int s;

	pthread_mutex_lock(&dlna_mutex);
	if (dlna_transport_uri[0] == '\0') {
		pthread_mutex_unlock(&dlna_mutex);
		printf("DLNA: no URI set\n");
		return -1;
	}

	s = dlna_stream_connect(dlna_transport_uri);
	pthread_mutex_unlock(&dlna_mutex);

	if (s < 0) {
		printf("DLNA: failed to connect to stream\n");
		return -1;
	}

	dlna_sock = s;
	fd = s;

	printf("DLNA: stream connected (fd=%d)\n", s);
	return 0;
}

static int
dlna_read(char *buf, int len)
{
	int n;

	if (dlna_sock < 0)
		return -1;

	n = recv(dlna_sock, buf, len, 0);
	if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
		return 0;
	return n;
}

static int
dlna_key(char key)
{
	switch (key) {
	case MVPW_KEY_PAUSE:
		pthread_mutex_lock(&dlna_mutex);
		if (dlna_transport_state == DLNA_PLAYING)
			dlna_transport_state = DLNA_PAUSED;
		else if (dlna_transport_state == DLNA_PAUSED)
			dlna_transport_state = DLNA_PLAYING;
		pthread_mutex_unlock(&dlna_mutex);
		return 0;
	case MVPW_KEY_STOP:
		pthread_mutex_lock(&dlna_mutex);
		dlna_transport_state = DLNA_STOPPED;
		pthread_mutex_unlock(&dlna_mutex);
		video_clear();
		return 1;
	default:
		return 0;
	}
}

static int
dlna_halt(void)
{
	if (dlna_sock >= 0) {
		close(dlna_sock);
		dlna_sock = -1;
	}
	fd = -1;

	pthread_mutex_lock(&dlna_mutex);
	dlna_transport_state = DLNA_STOPPED;
	pthread_mutex_unlock(&dlna_mutex);

	return 0;
}

/*
 * Public API
 */
int
dlna_init(void)
{
	pthread_attr_t attr;

	dlna_running = 1;
	dlna_transport_uri[0] = '\0';

	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 1024 * 64);

	if (pthread_create(&dlna_thread_id, &attr,
			   dlna_service_thread, NULL) != 0) {
		perror("DLNA: pthread_create");
		dlna_running = 0;
		return -1;
	}

	printf("DLNA: renderer initialized\n");
	return 0;
}

void
dlna_stop(void)
{
	if (!dlna_running)
		return;

	dlna_running = 0;
	pthread_join(dlna_thread_id, NULL);
	printf("DLNA: renderer stopped\n");
}

void
dlna_exit(void)
{
	dlna_halt();
}
