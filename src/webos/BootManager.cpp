// BootManager.cpp -- boot flow for LG webOS: source selection, assets.pak
// provisioning and the waiting screen.
//
// Runs between webos::initialize() and the game start. It owns the GL context
// that initialize() created and draws directly to the window framebuffer with
// OpenGL ES 1.x (no game fonts/assets involved). The game's data lives inside
// assets.pak, so an embedded 5x7 font is used here.
//
// Sources:
//   - "Internal": <exeDir>/assets.pak
//   - "USB": /tmp/usb/s*/assets.pak   (detected automatically when present)
//
// If the chosen source has no assets.pak, a tiny HTTP server starts on an
// ephemeral port and the screen shows "waiting for an assets.pak" with
// [Restart] and [Quit] buttons. The user uploads assets.pak through the
// served page; Restart re-scans and applies it (mounts it), Quit shuts the
// app down.
#ifdef WEBOS_PLATFORM

#include "webos/BootManager.h"

#include "platform/storage/AssetPak.h"
#include "webos/WebOSPlatform.h"

#include <SDL.h>

#include <GLES/gl.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <ctype.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace webos
{

namespace
{

// ---------------------------------------------------------------------------
// 5x7 bitmap font (ASCII 32..126). Each glyph is 7 lines of 5 bits.
// ---------------------------------------------------------------------------
const uint8_t kFont[][7] = {
	{0x00,0x00,0x00,0x00,0x00,0x00,0x00}, {0x04,0x04,0x04,0x04,0x04,0x00,0x04},
	{0x0A,0x0A,0x0A,0x00,0x00,0x00,0x00}, {0x0A,0x0A,0x1F,0x0A,0x1F,0x0A,0x0A},
	{0x04,0x0E,0x14,0x0E,0x05,0x0E,0x04}, {0x13,0x15,0x0A,0x04,0x0A,0x15,0x19},
	{0x0C,0x12,0x14,0x08,0x15,0x12,0x0D}, {0x0C,0x04,0x08,0x00,0x00,0x00,0x00},
	{0x04,0x08,0x10,0x10,0x10,0x08,0x04}, {0x04,0x02,0x01,0x01,0x01,0x02,0x04},
	{0x00,0x04,0x15,0x0E,0x15,0x04,0x00}, {0x00,0x04,0x04,0x1F,0x04,0x04,0x00},
	{0x00,0x00,0x00,0x00,0x00,0x04,0x08}, {0x00,0x00,0x00,0x1F,0x00,0x00,0x00},
	{0x00,0x00,0x00,0x00,0x00,0x00,0x04}, {0x01,0x02,0x04,0x08,0x10,0x20,0x40},
	{0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},
	{0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}, {0x0E,0x11,0x01,0x06,0x01,0x11,0x0E},
	{0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, {0x1F,0x10,0x10,0x1E,0x01,0x01,0x1E},
	{0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, {0x1F,0x01,0x02,0x04,0x08,0x08,0x08},
	{0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, {0x0E,0x11,0x11,0x0F,0x01,0x01,0x0E},
	{0x00,0x04,0x00,0x00,0x00,0x04,0x00}, {0x00,0x04,0x00,0x00,0x00,0x04,0x08},
	{0x02,0x04,0x08,0x10,0x08,0x04,0x02}, {0x00,0x00,0x1F,0x00,0x1F,0x00,0x00},
	{0x08,0x04,0x02,0x01,0x02,0x04,0x08}, {0x0E,0x11,0x01,0x02,0x04,0x00,0x04},
	{0x0E,0x11,0x17,0x15,0x15,0x08,0x06}, {0x04,0x0A,0x11,0x11,0x1F,0x11,0x11},
	{0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}, {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E},
	{0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}, {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F},
	{0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}, {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F},
	{0x11,0x11,0x11,0x1F,0x11,0x11,0x11}, {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E},
	{0x01,0x01,0x01,0x01,0x11,0x11,0x0E}, {0x11,0x12,0x14,0x18,0x14,0x12,0x11},
	{0x10,0x10,0x10,0x10,0x10,0x10,0x1F}, {0x11,0x1B,0x15,0x15,0x11,0x11,0x11},
	{0x11,0x11,0x19,0x15,0x13,0x11,0x11}, {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E},
	{0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}, {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D},
	{0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}, {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E},
	{0x1F,0x04,0x04,0x04,0x04,0x04,0x04}, {0x11,0x11,0x11,0x11,0x11,0x11,0x0E},
	{0x11,0x11,0x11,0x11,0x11,0x0A,0x04}, {0x11,0x11,0x11,0x15,0x15,0x15,0x0A},
	{0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}, {0x11,0x11,0x11,0x0A,0x04,0x04,0x04},
	{0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}, {0x0E,0x08,0x08,0x08,0x08,0x08,0x0E},
	{0x10,0x08,0x04,0x02,0x01,0x00,0x00}, {0x0E,0x02,0x02,0x02,0x02,0x02,0x0E},
	{0x00,0x04,0x0A,0x11,0x00,0x00,0x00}, {0x00,0x00,0x00,0x00,0x00,0x00,0x1F},
	{0x08,0x04,0x02,0x00,0x00,0x00,0x00}, {0x00,0x00,0x0E,0x01,0x0F,0x11,0x0F},
	{0x10,0x10,0x1E,0x11,0x11,0x11,0x1E}, {0x00,0x00,0x0F,0x10,0x10,0x10,0x0F},
	{0x01,0x01,0x0F,0x11,0x11,0x11,0x0F}, {0x00,0x00,0x0E,0x11,0x1F,0x10,0x0E},
	{0x03,0x04,0x04,0x1E,0x04,0x04,0x04}, {0x00,0x0F,0x11,0x11,0x11,0x0F,0x01},
	{0x10,0x10,0x1E,0x11,0x11,0x11,0x11}, {0x04,0x00,0x0C,0x04,0x04,0x04,0x0E},
	{0x02,0x00,0x06,0x02,0x02,0x12,0x0C}, {0x10,0x10,0x12,0x14,0x18,0x14,0x12},
	{0x0C,0x04,0x04,0x04,0x04,0x04,0x0E}, {0x00,0x00,0x1A,0x15,0x15,0x15,0x11},
	{0x00,0x00,0x1E,0x11,0x11,0x11,0x11}, {0x00,0x00,0x0E,0x11,0x11,0x11,0x0E},
	{0x00,0x1E,0x11,0x11,0x11,0x1E,0x10}, {0x00,0x0F,0x11,0x11,0x11,0x0F,0x01},
	{0x00,0x00,0x16,0x19,0x10,0x10,0x10}, {0x00,0x00,0x0F,0x10,0x0E,0x01,0x1E},
	{0x04,0x04,0x1E,0x04,0x04,0x04,0x03}, {0x00,0x00,0x11,0x11,0x11,0x13,0x0D},
	{0x00,0x00,0x11,0x11,0x11,0x0A,0x04}, {0x00,0x00,0x11,0x15,0x15,0x15,0x0A},
	{0x00,0x00,0x11,0x0A,0x04,0x0A,0x11}, {0x00,0x11,0x11,0x11,0x0F,0x01,0x0E},
	{0x00,0x00,0x1F,0x02,0x04,0x08,0x1F}, {0x02,0x04,0x04,0x08,0x04,0x04,0x02},
	{0x04,0x04,0x04,0x04,0x04,0x04,0x04}, {0x08,0x04,0x04,0x02,0x04,0x04,0x08},
	{0x00,0x00,0x00,0x00,0x00,0x00,0x00},
};

constexpr int kGlyphW = 5;
constexpr int kGlyphH = 7;
// Integer text scale so the 5x7 font is legible on a 1080p TV screen.
constexpr int kTextScale = 3;

void drawChar(int x, int y, uint8_t c, uint32_t color)
{
	c = (c < 32 || c > 126) ? '?' : c;
	const uint8_t *g = kFont[c - 32];
	const float r = ((color >> 16) & 0xff) / 255.0f;
	const float g2 = ((color >> 8) & 0xff) / 255.0f;
	const float b = (color & 0xff) / 255.0f;

	// GLES 1.x has no immediate mode: collect quads into a tight triangle list.
	// Each glyph pixel is drawn as a kTextScale x kTextScale quad.
	static constexpr int kMaxPx = kGlyphW * kGlyphH; // 35
	GLfloat verts[6 * 2 * kMaxPx];
	GLubyte cols[6 * 4 * kMaxPx];
	int vn = 0;

	auto quad = [&](float x0, float y0, float x1, float y1)
	{
		const float vx[12] = { x0, y0,  x1, y0,  x0, y1,  x0, y1,  x1, y0,  x1, y1 };
		for (int i = 0; i < 6; ++i)
		{
			const int k = vn * 2;
			verts[k] = vx[i * 2];
			verts[k + 1] = vx[i * 2 + 1];
			const int ck = vn * 4;
			cols[ck] = (GLubyte)(r * 255.0f);
			cols[ck + 1] = (GLubyte)(g2 * 255.0f);
			cols[ck + 2] = (GLubyte)(b * 255.0f);
			cols[ck + 3] = 255;
			++vn;
		}
	};

	for (int row = 0; row < kGlyphH; ++row)
	{
		const uint8_t bits = g[row];
		for (int col = 0; col < kGlyphW; ++col)
		{
			if (!(bits & (1u << (4 - col))))
				continue;
			const float px = static_cast<float>(x + col * kTextScale);
			const float py = static_cast<float>(y + row * kTextScale);
			quad(px, py, px + static_cast<float>(kTextScale), py + static_cast<float>(kTextScale));
		}
	}

	if (vn == 0)
		return;
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
	glVertexPointer(2, GL_FLOAT, 0, verts);
	glColorPointer(4, GL_UNSIGNED_BYTE, 0, cols);
	glDrawArrays(GL_TRIANGLES, 0, vn);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);
}

int textWidth(const std::string &s)
{
	return static_cast<int>(s.size()) * (kGlyphW + 1) * kTextScale;
}

void drawText(int x, int y, const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	int cx = x + (kTextScale / 2); // small leading pad so glyphs have breathing room
	for (const char *p = buf; *p; ++p)
	{
		drawChar(cx, y, static_cast<uint8_t>(*p), 0xffffff);
		cx += (kGlyphW + 1) * kTextScale;
	}
}

void fillRect(int x0, int y0, int x1, int y1, uint32_t color)
{
	const float r = ((color >> 16) & 0xff) / 255.0f;
	const float g = ((color >> 8) & 0xff) / 255.0f;
	const float b = (color & 0xff) / 255.0f;
	const float a = ((color >> 24) & 0xff) / 255.0f;

	const GLfloat verts[12] = {
		(float)x0, (float)y0,  (float)x1, (float)y0,  (float)x0, (float)y1,
		(float)x0, (float)y1,  (float)x1, (float)y0,  (float)x1, (float)y1,
	};
	glEnableClientState(GL_VERTEX_ARRAY);
	glDisableClientState(GL_COLOR_ARRAY);
	glColor4f(r, g, b, a);
	glVertexPointer(2, GL_FLOAT, 0, verts);
	glDrawArrays(GL_TRIANGLES, 0, 6);
	glDisableClientState(GL_VERTEX_ARRAY);
}

// ---------------------------------------------------------------------------
// Boot flow state
// ---------------------------------------------------------------------------
enum class Phase { SourceSelect, Waiting };

bool g_quit = false;
bool g_start = false;
int  g_usbDetected = 0;
std::string g_sourceDir;
bool g_sourceIsUsb = false;
Phase g_phase = Phase::SourceSelect;
int  g_sel = 0;
bool g_uploadReceived = false;

// ---------------------------------------------------------------------------
// Filesystem helpers
// ---------------------------------------------------------------------------
bool fileExists(const std::string &p)
{
	struct stat st;
	return ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool dirExists(const std::string &p)
{
	struct stat st;
	return ::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// Returns the USB source directory holding assets.pak, or "" if none.
std::string findUsbSource()
{
	DIR *d = opendir("/tmp/usb");
	if (!d)
		return "";
	std::string found;
	struct dirent *e;
	while ((e = readdir(d)) != nullptr)
	{
		if (e->d_name[0] == '.' || e->d_name[0] != 's')
			continue;
		const std::string dir = std::string("/tmp/usb/") + e->d_name;
		if (dirExists(dir) && fileExists(dir + "/assets.pak"))
		{
			found = dir;
			break;
		}
	}
	closedir(d);
	return found;
}

std::string sourcePakPath(const std::string &dir)
{
	return (std::filesystem::path(dir) / "assets.pak").string();
}

// ---------------------------------------------------------------------------
// Tiny HTTP server (thread). Serves a page and accepts a raw-body POST of
// assets.pak, saving it into the chosen source directory.
// ---------------------------------------------------------------------------
class HttpServer
{
public:
	int listenFd = -1;
	int port = 0;
	std::string destDir;
	std::thread th;
	std::atomic<bool> stopping{false};

	void stop()
	{
		// Set the flag FIRST so a serve() loop blocked in poll() wakes up within
		// the poll timeout and exits on its own -- then it is safe to join().
		stopping.store(true);
		if (listenFd >= 0)
		{
			::shutdown(listenFd, SHUT_RDWR);
			::close(listenFd);
			listenFd = -1;
		}
		// Best-effort wake: send to the closed fd so a poll() returns instantly.
		if (th.joinable())
			th.join();
		stopping.store(false);
	}

	bool start(const std::string &dir)
	{
		stop();
		destDir = dir;
		stopping.store(false);
		listenFd = ::socket(AF_INET, SOCK_STREAM, 0);
		if (listenFd < 0)
		{
			log("boot http: socket() failed: %s", strerror(errno));
			return false;
		}
		int one = 1;
		::setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		struct sockaddr_in addr;
		memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_ANY);
		addr.sin_port = 0;
		if (::bind(listenFd, (struct sockaddr *)&addr, sizeof(addr)) != 0)
		{
			log("boot http: bind() failed: %s", strerror(errno));
			::close(listenFd);
			listenFd = -1;
			return false;
		}
		socklen_t alen = sizeof(addr);
		if (::getsockname(listenFd, (struct sockaddr *)&addr, &alen) == 0)
			port = ntohs(addr.sin_port);
		if (::listen(listenFd, 4) != 0)
		{
			log("boot http: listen() failed: %s", strerror(errno));
			::close(listenFd);
			listenFd = -1;
			return false;
		}
		log("boot http: listening on 0.0.0.0:%d, saving assets.pak to %s", port, destDir.c_str());
		return true;
	}

	void serve()
	{
		for (;;)
		{
			if (stopping.load())
				break;
			if (listenFd < 0)
				break;

			// poll() with a short timeout so stop() is noticed promptly even if
			// the listening socket is left in a state where poll returns EMFILE.
			struct pollfd pfd;
			pfd.fd = listenFd;
			pfd.events = POLLIN;
			int pr = ::poll(&pfd, 1, 250);
			if (pr < 0 && errno != EINTR)
			{
				if (stopping.load())
					break;
				log("boot http: poll() failed: %s", strerror(errno));
				break;
			}
			if (pr <= 0)
				continue; // timeout or EINTR; re-check stopping

			struct sockaddr_in cl;
			socklen_t clen = sizeof(cl);
			int c = ::accept(listenFd, (struct sockaddr *)&cl, &clen);
			if (c < 0)
			{
				if (errno == EINTR || errno == EAGAIN || errno == ECONNABORTED)
					continue;
				if (stopping.load())
					break;
				log("boot http: accept() failed: %s", strerror(errno));
				continue;
			}
			handleClient(c);
		}
	}

private:
	void handleClient(int c)
	{
		char head[8192];
		int n = readRequestHead(c, head, sizeof(head));
		if (n <= 0)
		{
			::close(c);
			return;
		}
		std::string req(head, (size_t)n);
		if (req.rfind("GET", 0) == 0)
			servePage(c);
		else if (req.rfind("POST", 0) == 0)
			serveUpload(c, head);
		else
		{
			const char *r = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
			(void)!::send(c, r, (int)strlen(r), MSG_NOSIGNAL);
			::close(c);
		}
	}

	int readRequestHead(int c, char *buf, int cap)
	{
		int total = 0;
		while (total < cap - 1)
		{
			char ch;
			ssize_t n = ::recv(c, &ch, 1, 0);
			if (n <= 0)
				return total;
			buf[total++] = ch;
			if (total >= 4 && buf[total-1] == '\n' && buf[total-2] == '\r' &&
			    buf[total-3] == '\n' && buf[total-4] == '\r')
				break;
		}
		return total;
	}

	static std::string headerValue(const std::string &head, const char *name)
	{
		const std::string target(std::string(name) + ":");
		// Case-insensitive search of "name:" at line starts.
		size_t pos = 0;
		while (pos < head.size())
		{
			size_t eol = head.find('\n', pos);
			if (eol == std::string::npos)
				eol = head.size();
			std::string line = head.substr(pos, eol - pos);
			if (!line.empty() && line.back() == '\r')
				line.pop_back();
			std::string ll = line;
			for (char &ch : ll)
				ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
			if (ll.rfind(target, 0) == 0)
			{
				std::string v = line.substr(target.size());
				while (!v.empty() && (v.front() == ' ' || v.front() == '\t'))
					v.erase(v.begin());
				return v;
			}
			pos = eol + 1;
		}
		return "";
	}

	static void servePage(int c)
	{
		const char *page =
			"HTTP/1.1 200 OK\r\n"
			"Content-Type: text/html; charset=utf-8\r\n"
			"Connection: close\r\n\r\n"
			"<!doctype html><html><head><meta charset=utf-8><title>OptiCraft webOS</title>"
			"<style>body{font-family:sans-serif;background:#111;color:#eee;display:flex;"
			"flex-direction:column;align-items:center;padding-top:40px}"
			"h1{color:#4f8}input[type=file]{margin:20px}.bar{width:400px;height:10px;background:#333;}"
			".bar>div{height:10px;width:0;background:#4f8}#s{margin-top:10px}</style></head><body>"
			"<h1>OptiCraft webOS</h1>"
			"<p>Click to choose <b>assets.pak</b>, or drag &amp; drop it:</p>"
			"<input type=file id=f>"
			"<div class=bar><div id=bar></div></div><div id=s></div>"
			"<script>"
			"var f=document.getElementById('f'),bar=document.getElementById('bar'),s=document.getElementById('s');"
			"function up(file){if(!file)return;if(file.name!=='assets.pak'){s.textContent='must be assets.pak';return;}"
			"var x=new XMLHttpRequest();x.open('POST','/upload',true);"
			"x.setRequestHeader('Content-Type','application/octet-stream');"
			"x.upload.onprogress=function(e){if(e.lengthComputable)bar.style.width=(e.loaded/e.total*100)+'%';};"
			"x.onload=function(){s.textContent=x.status==200?'OK, '+file.size+' bytes. Press Restart on TV.':'FAILED '+x.status;};"
			"x.onerror=function(){s.textContent='network error';};x.send(file);}"
			"f.onchange=function(){up(f.files[0]);};"
			"document.addEventListener('dragover',function(e){e.preventDefault();});"
			"document.addEventListener('drop',function(e){e.preventDefault();up(e.dataTransfer.files[0]);});"
			"</script></body></html>";
		(void)!::send(c, page, (int)strlen(page), MSG_NOSIGNAL);
		::close(c);
	}

	void serveUpload(int c, const std::string &head)
	{
		const std::string cl = headerValue(head, "Content-Length");
		(void)cl; // read body to EOF (Connection: close from our page)

		const std::string tmp = "/tmp/boot-upload.bin";
		FILE *out = fopen(tmp.c_str(), "wb");
		if (!out)
		{
			const char *r = "HTTP/1.1 500 Server Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
			(void)!::send(c, r, (int)strlen(r), MSG_NOSIGNAL);
			::close(c);
			return;
		}

		long total = 0;
		char buf[65536];
		for (;;)
		{
			ssize_t n = ::recv(c, buf, sizeof(buf), 0);
			if (n <= 0)
				break;
			fwrite(buf, 1, (size_t)n, out);
			total += n;
		}
		fclose(out);

		const char *ok = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
		const char *bad = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";

		if (total > 0)
		{
			const std::string target = this->destDir + "/assets.pak";
			if (::rename(tmp.c_str(), target.c_str()) == 0)
			{
				g_uploadReceived = true;
				log("boot http: saved assets.pak (%ld bytes) to %s", total, target.c_str());
				(void)!::send(c, ok, (int)strlen(ok), MSG_NOSIGNAL);
			}
			else
			{
				log("boot http: rename to %s failed: %s", target.c_str(), strerror(errno));
				::unlink(tmp.c_str());
				(void)!::send(c, bad, (int)strlen(bad), MSG_NOSIGNAL);
			}
		}
		else
		{
			::unlink(tmp.c_str());
			(void)!::send(c, bad, (int)strlen(bad), MSG_NOSIGNAL);
		}
		::close(c);
	}
};

HttpServer g_server;

// ---------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------
void screenClear()
{
	glViewport(0, 0, width(), height());
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_ALPHA_TEST);
	glDisable(GL_FOG);
	glDisable(GL_LIGHTING);
	glDisable(GL_CULL_FACE);
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrthof(0.0f, static_cast<GLfloat>(width()), static_cast<GLfloat>(height()), 0.0f, -1.0f, 1.0f);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
}

void renderSourceSelect()
{
	const int W = width(), H = height();
	const int lineH = (kGlyphH + 1) * kTextScale; // ~24 px per text line
	fillRect(0, 0, W, H, 0xff101418);

	int y = std::max(40, H / 2 - (int)(lineH * 5.2f));
	drawText(W / 2 - textWidth("OptiCraft webOS") / 2, y, "OptiCraft webOS");
	y += lineH * 2;
	drawText(W / 2 - textWidth("Choose where assets.pak comes from") / 2, y,
	         "Choose where assets.pak comes from");
	y += lineH * 3;

	const char *internalLabel = "Internal  (app directory)";
	const char *usbLabel = g_usbDetected == 0
		? "USB  (/tmp/usb/s*) - no drive"
		: "USB  (/tmp/usb/s*) - ready";

	const int butW = 720, butH = 90, cx = W / 2;

	fillRect(cx - butW / 2, y, cx + butW / 2, y + butH, g_sel == 0 ? 0xff2f6f3f : 0xff20242a);
	drawText(cx - textWidth(internalLabel) / 2, y + butH / 2 - lineH / 2, "%s", internalLabel);
	y += butH + lineH;

	fillRect(cx - butW / 2, y, cx + butW / 2, y + butH, g_sel == 1 ? 0xff2f6f3f : 0xff20242a);
	drawText(cx - textWidth(usbLabel) / 2, y + butH / 2 - lineH / 2, "%s", usbLabel);
	y += butH + lineH * 3;

	drawText(cx - textWidth("A / X : confirm    left/right : move    B / Start : quit") / 2, y,
	         "A / X : confirm    left/right : move    B / Start : quit");
}

void renderWaiting()
{
	const int W = width(), H = height();
	const int lineH = (kGlyphH + 1) * kTextScale; // ~24 px per text line
	fillRect(0, 0, W, H, 0xff101418);

	int y = std::max(40, H / 2 - (int)(lineH * 6.0f));
	drawText(W / 2 - textWidth("OptiCraft webOS") / 2, y, "OptiCraft webOS");
	y += lineH * 2;
	drawText(W / 2 - textWidth("waiting for an assets.pak") / 2, y, "waiting for an assets.pak");
	y += lineH * 2;

	const bool have = fileExists(sourcePakPath(g_sourceDir));
	const char *st = have ? "assets.pak present - press Restart" : "assets.pak missing";
	drawText(W / 2 - textWidth(st) / 2, y, "%s", st);
	y += lineH * 2;

	if (g_server.port > 0)
	{
		drawText(W / 2 - textWidth("open in a browser on the same network:") / 2, y,
		         "open in a browser on the same network:");
		y += lineH;
		char url[160];
		snprintf(url, sizeof(url), "http://<tv-ip>:%d   (upload assets.pak)", g_server.port);
		drawText(W / 2 - textWidth(url) / 2, y, "%s", url);
		y += lineH;
	}

	y += lineH;
	const int butW = 300, butH = 90, cx = W / 2;
	for (int i = 0; i < 2; ++i)
	{
		const int x0 = cx - butW - 16 + i * (butW + 32);
		const char *label = (i == 0) ? "Restart" : "Quit";
		fillRect(x0, y, x0 + butW, y + butH, g_sel == i ? 0xff2f6f3f : 0xff20242a);
		drawText(x0 + butW / 2 - textWidth(label) / 2, y + butH / 2 - lineH / 2, "%s", label);
	}
	y += butH + lineH * 2;

	drawText(cx - textWidth("Restart applies the new assets.pak") / 2, y,
	         "Restart applies the new assets.pak");
	y += lineH;
	drawText(cx - textWidth("A / X : select    left/right : move    B / Start : quit") / 2, y,
	         "A / X : select    left/right : move    B / Start : quit");
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------
void pollBootInput()
{
	SDL_Event e;
	while (SDL_PollEvent(&e))
	{
		switch (e.type)
		{
			case SDL_QUIT:
				g_quit = true;
				break;
			case SDL_CONTROLLERBUTTONDOWN:
				if (e.cbutton.button == SDL_CONTROLLER_BUTTON_B ||
				    e.cbutton.button == SDL_CONTROLLER_BUTTON_BACK ||
				    e.cbutton.button == SDL_CONTROLLER_BUTTON_START)
					g_quit = true;
				else if (e.cbutton.button == SDL_CONTROLLER_BUTTON_A ||
				         e.cbutton.button == SDL_CONTROLLER_BUTTON_X)
					g_start = true;
				else if (e.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_LEFT ||
				         e.cbutton.button == SDL_CONTROLLER_BUTTON_DPAD_RIGHT)
					g_sel = 1 - g_sel;
				break;
			case SDL_KEYDOWN:
				if (e.key.keysym.sym == SDLK_ESCAPE || e.key.keysym.sym == SDLK_BACKSPACE)
					g_quit = true;
				else if (e.key.keysym.sym == SDLK_RETURN || e.key.keysym.sym == SDLK_SPACE)
					g_start = true;
				else if (e.key.keysym.sym == SDLK_LEFT || e.key.keysym.sym == SDLK_RIGHT)
					g_sel = 1 - g_sel;
				break;
			default:
				break;
		}
	}
}

} // namespace

// ---------------------------------------------------------------------------
// Public: mount assets.pak from the chosen source directory.
// ---------------------------------------------------------------------------
bool bootManagerMountAssets()
{
	std::string dir = g_sourceDir.empty() ? exeDir() : g_sourceDir;
	const std::string pakPath = sourcePakPath(dir);
	bool ret = false;
	if (fileExists(pakPath))
		ret = AssetPak::mountFile(pakPath);
	log("boot: mount assets.pak from %s -> %s", pakPath.c_str(), ret ? "yes" : "no");
	return ret;
}

// ---------------------------------------------------------------------------
// Public: run the whole boot flow. Returns true to start the game, false to
// quit the app.
// ---------------------------------------------------------------------------
bool bootManagerRun()
{
	g_quit = false;
	g_start = false;
	g_sel = 0;
	g_uploadReceived = false;
	g_phase = Phase::SourceSelect;

	const std::string usbFound = findUsbSource();
	g_usbDetected = usbFound.empty() ? 0 : 1;

	bool started = false;
	while (!g_quit)
	{
		pollBootInput();

		if (g_start)
		{
			g_start = false;
			if (g_phase == Phase::SourceSelect)
			{
				if (g_sel == 1 && g_usbDetected)
				{
					g_sourceDir = findUsbSource();
					g_sourceIsUsb = true;
				}
				else
				{
					g_sourceDir = exeDir();
					g_sourceIsUsb = false;
				}
				g_phase = Phase::Waiting;
				g_sel = 0;
			}
			else if (g_phase == Phase::Waiting)
			{
				if (g_sel == 0)
				{
					// Restart: check the source again; if present, start.
					g_server.stop();
					g_uploadReceived = false;
					if (fileExists(sourcePakPath(g_sourceDir)))
					{
						started = true;
						break;
					}
				}
				else
				{
					g_quit = true;
				}
			}
		}

		// Keep the HTTP server running exactly while waiting for a pak.
		const bool needHttp = (g_phase == Phase::Waiting) &&
		                      !fileExists(sourcePakPath(g_sourceDir));
		if (needHttp && g_server.listenFd < 0)
		{
			if (g_server.start(g_sourceDir))
				g_server.th = std::thread(&HttpServer::serve, &g_server);
		}
		else if (!needHttp && g_server.listenFd >= 0)
		{
			g_server.stop();
		}

		screenClear();
		if (g_phase == Phase::SourceSelect)
			renderSourceSelect();
		else
			renderWaiting();
		presentFrame();

		SDL_Delay(16);
	}

	g_server.stop();
	return started;
}

} // namespace webos

#endif // WEBOS_PLATFORM