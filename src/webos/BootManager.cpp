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
#include "webos/WebOSRender.h"

#include <SDL.h>

#include <GLES/gl.h>

#include "stb_image.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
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
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

namespace webos
{

namespace
{

// OpenGL ES 1.x has no GL_QUADS. The game's WebOSGles render backend keeps
// the four vertices in perimeter order and expands each quad through the
// shared 0,1,2 / 0,2,3 index pattern (same layout as its quad IBO). Use the
// exact same client-index expansion here so the boot screen takes the same
// triangle path as the in-game renderer instead of a hand-ordered strip.
void drawQuadIndexed()
{
	static const GLushort kQuadIndices[6] = { 0, 1, 2, 0, 2, 3 };
	glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, kQuadIndices);
}

void fillRect(int x0, int y0, int x1, int y1, uint32_t color)
{
	const float r = (color & 0xff) / 255.0f;      // mcColor packs ABGR: red = LSB
	const float g = ((color >> 8) & 0xff) / 255.0f;
	const float b = ((color >> 16) & 0xff) / 255.0f;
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
	// Upload progress shown on the webOS waiting screen:
	// 0 = idle, 1 = receiving ("uploading... wait"), 2 = done, 3 = failed.
	std::atomic<int>  uploadState{0};
	std::atomic<long> uploadBytes{0};
	std::atomic<long> uploadTotal{0};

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
		uploadState.store(0);
		uploadBytes.store(0);
		uploadTotal.store(0);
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
		// Prefer a fixed, memorable port so the on-screen URL is always the
		// same; fall back to an ephemeral port only if 41600 is unavailable.
		addr.sin_port = htons(41600);
		if (::bind(listenFd, (struct sockaddr *)&addr, sizeof(addr)) != 0)
		{
			log("boot http: bind 41600 failed (%s), using ephemeral port", strerror(errno));
			addr.sin_port = 0;
			if (::bind(listenFd, (struct sockaddr *)&addr, sizeof(addr)) != 0)
			{
				log("boot http: bind() failed: %s", strerror(errno));
				::close(listenFd);
				listenFd = -1;
				return false;
			}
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
			serveUpload(c, req);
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
		long want = 0;
		const std::string cl = headerValue(head, "Content-Length");
		if (!cl.empty())
			want = std::atol(cl.c_str());

		const std::string target = this->destDir + "/assets.pak";
		// Write the temp file next to the destination (not /tmp, which is a
		// small tmpfs on the TV and can fill up on a ~200 MB assets.pak), then
		// rename atomically once complete.
		const std::string tmp = target + ".part";
		FILE *out = fopen(tmp.c_str(), "wb");
		if (!out)
		{
			uploadState.store(3);
			const char *r = "HTTP/1.1 500 Server Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
			(void)!::send(c, r, (int)strlen(r), MSG_NOSIGNAL);
			::close(c);
			return;
		}

		// iOS/WebKit keeps the connection open after sending the body while it
		// waits for the response, so reading until EOF would never return and the
		// upload would freeze at the end. Read exactly Content-Length bytes and
		// reply immediately. A receive timeout guards against a missing length.
		struct timeval tv;
		tv.tv_sec = 30;
		tv.tv_usec = 0;
		::setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

		if (want <= 0)
			want = 1L << 30; // no length given: cap at 1 GiB, stop on timeout

		uploadBytes.store(0);
		uploadTotal.store(want);
		uploadState.store(1); // receiving -> screen shows "uploading... wait"

		long total = 0;
		char buf[65536];
		while (total < want)
		{
			long left = want - total;
			size_t toread = (size_t)std::min<long>(left, (long)sizeof(buf));
			ssize_t n = ::recv(c, buf, toread, 0);
			if (n <= 0)
				break; // client closed or (only with no length) timed out
			fwrite(buf, 1, (size_t)n, out);
			total += n;
			uploadBytes.store(total);
		}
		fclose(out);

		const char *ok = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
		const char *bad = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";

		if (total > 0)
		{
			if (::rename(tmp.c_str(), target.c_str()) == 0)
			{
				g_uploadReceived = true;
				uploadState.store(2); // done -> screen shows "Done! ..."
				log("boot http: saved assets.pak (%ld bytes) to %s", total, target.c_str());
				(void)!::send(c, ok, (int)strlen(ok), MSG_NOSIGNAL);
			}
			else
			{
				uploadState.store(3);
				log("boot http: rename to %s failed: %s", target.c_str(), strerror(errno));
				::unlink(tmp.c_str());
				(void)!::send(c, bad, (int)strlen(bad), MSG_NOSIGNAL);
			}
		}
		else
		{
			uploadState.store(3);
			::unlink(tmp.c_str());
			(void)!::send(c, bad, (int)strlen(bad), MSG_NOSIGNAL);
		}
		::close(c);
	}
};

HttpServer g_server;

// ---------------------------------------------------------------------------
// Textures (loaded from the bootassets folder bundled with the app)
// ---------------------------------------------------------------------------
struct BootTexture
{
	GLuint id = 0;
	int w = 0;
	int h = 0;
};

BootTexture g_texPanorama[6];
BootTexture g_texLogo;
BootTexture g_texGui;
BootTexture g_texFont;
bool       g_texturesLoaded = false;

// GLES1 needs POT textures; all our PNGs are 256x256 already (power of two).
bool loadPngTexture(const std::string &path, BootTexture &out)
{
	int w = 0, h = 0, comp = 0;
	stbi_uc *px = stbi_load(path.c_str(), &w, &h, &comp, 4);
	if (px == nullptr)
	{
		log("boot: failed to load PNG %s (%s)", path.c_str(), stbi_failure_reason());
		return false;
	}
	GLuint t = 0;
	glGenTextures(1, &t);
	glBindTexture(GL_TEXTURE_2D, t);
	// Filtering/clamp MUST be set or the texture is incomplete (default min
	// filter is mipmapped) and GL draws it as white/nothing. Nearest keeps the
	// pixel-art look.
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	// OpenGL treats the first byte row of glTexImage2D as the BOTTOM of the
	// texture, while stbi_load returns the top row first. Flip the rows so the
	// texture is stored upright; then UV (0,0) = top-left of the image and the
	// 2D UI draws it the right way round (no v-flip needed at draw time).
	{
		const int rowBytes = w * 4;
		std::vector<stbi_uc> flipped(static_cast<std::size_t>(rowBytes) * h);
		for (int y = 0; y < h; ++y)
			std::memcpy(&flipped[static_cast<std::size_t>(y) * rowBytes],
			            &px[static_cast<std::size_t>(h - 1 - y) * rowBytes],
			            static_cast<std::size_t>(rowBytes));
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, flipped.data());
	}
	// Report any GL error right after upload for easy diagnosis on the TV log.
	{
		GLenum e = glGetError();
		if (e != GL_NO_ERROR)
			log("boot: GL error %#x uploading %s", (unsigned)e, path.c_str());
	}
	glBindTexture(GL_TEXTURE_2D, 0);
	stbi_image_free(px);
	out.id = t;
	out.w = w;
	out.h = h;
	log("boot: loaded texture %s (%dx%d)", path.c_str(), w, h);
	return true;
}

bool loadBootTextures()
{
	const std::string dir = exeDir() + "bootassets/";
	bool ok = true;
	for (int i = 0; i < 6; ++i)
		ok &= loadPngTexture(dir + "panorama" + std::to_string(i) + ".png", g_texPanorama[i]);
	ok &= loadPngTexture(dir + "mclogo.png", g_texLogo);
	ok &= loadPngTexture(dir + "gui.png", g_texGui);
	ok &= loadPngTexture(dir + "glyph_00.png", g_texFont);
	g_texturesLoaded = true;
	return ok;
}

uint32_t mcColor(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255); // defined below

// Tinted glyph sheets for coloured text under GL_REPLACE (which ignores the
// vertex colour, so colour is baked into a per-colour copy of the font).
std::map<uint32_t, BootTexture> g_tintedFonts;
std::mutex                      g_tintMutex;

// Returns a copy of the glyph sheet recoloured to the given ABGR `color`
// (alpha preserved), cached per colour.
const BootTexture &tintedFont(uint32_t color)
{
	{
		std::lock_guard<std::mutex> lk(g_tintMutex);
		auto it = g_tintedFonts.find(color);
		if (it != g_tintedFonts.end())
			return it->second;
	}
	const float r = (color & 0xff) / 255.0f;          // mcColor packs ABGR: red is LSB
	const float g = ((color >> 8) & 0xff) / 255.0f;
	const float b = ((color >> 16) & 0xff) / 255.0f;

	int w = 0, h = 0, comp = 0;
	const std::string dir = exeDir() + "bootassets/";
	stbi_uc *px = stbi_load((dir + "glyph_00.png").c_str(), &w, &h, &comp, 4);
	if (px == nullptr)
		return g_texFont;

	std::vector<stbi_uc> tinted(static_cast<std::size_t>(w) * h * 4);
	for (int i = 0; i < w * h; ++i)
	{
		const int o = i * 4;
		tinted[o + 0] = static_cast<stbi_uc>(px[o + 0] * r);
		tinted[o + 1] = static_cast<stbi_uc>(px[o + 1] * g);
		tinted[o + 2] = static_cast<stbi_uc>(px[o + 2] * b);
		tinted[o + 3] = px[o + 3];
	}
	stbi_image_free(px);

	GLuint id = 0;
	glGenTextures(1, &id);
	glBindTexture(GL_TEXTURE_2D, id);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	// Recode: flip rows so the tinted sheet matches the base font orientation.
	std::vector<stbi_uc> flipped(static_cast<std::size_t>(w) * h * 4);
	const int rowBytes = w * 4;
	for (int y = 0; y < h; ++y)
		std::memcpy(&flipped[static_cast<std::size_t>(y) * rowBytes],
		            &tinted[static_cast<std::size_t>(h - 1 - y) * rowBytes],
		            static_cast<std::size_t>(rowBytes));
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, flipped.data());
	glBindTexture(GL_TEXTURE_2D, 0);

	BootTexture t; t.id = id; t.w = w; t.h = h;
	std::lock_guard<std::mutex> lk(g_tintMutex);
	g_tintedFonts[color] = t;
	return g_tintedFonts[color];
}

// Draw a texture region as a quad in 2D screen space (ortho already set,
// y grows down the screen). sx,sy = pixel topleft in the texture, w,h = size
// in pixels, dx,dy = screen topleft, dw,dh = screen size.
//
// Uses GL_REPLACE texturing (alpha from the texture; caller toggles GL_BLEND)
// -- this is the exact fixed-function path the game's own blit uses and the
// one that reliably renders on this panel (GL_MODULATE + client colour was
// drawing white here). The texture's RGB/alpha is used directly; the caller is
// responsible for enabling GL_BLEND when the texture has transparency.
void drawTexturedQuad(const BootTexture &t,
                      float sx, float sy, float sw, float sh,
                      float dx, float dy, float dw, float dh)
{
	glActiveTexture(GL_TEXTURE0);
	glClientActiveTexture(GL_TEXTURE0);
	glEnable(GL_TEXTURE_2D);
	glBindTexture(GL_TEXTURE_2D, t.id);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	glColor4f(1.0f, 1.0f, 1.0f, 1.0f);

	const float u0 = sx / static_cast<float>(t.w);
	const float u1 = (sx + sw) / static_cast<float>(t.w);
	// Textures are row-flipped at upload, so image row 0 lives at GL v=1 and
	// the last row at v=0. Map the source region top (image row `sy`) to the
	// screen top: that pixel is at v=(t.h - sy)/t.h.
	const float vTop = (t.h - sy) / static_cast<float>(t.h);
	const float vBot = (t.h - sy - sh) / static_cast<float>(t.h);

	// Vertices in perimeter order (TL, TR, BR, BL) for drawQuadIndexed().
	const GLfloat verts[8] = { dx, dy,  dx + dw, dy,  dx + dw, dy + dh,  dx, dy + dh };
	const GLfloat uvs[8]   = { u0, vTop,  u1, vTop,  u1, vBot,  u0, vBot };
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisableClientState(GL_COLOR_ARRAY);
	glVertexPointer(2, GL_FLOAT, 0, verts);
	glTexCoordPointer(2, GL_FLOAT, 0, uvs);
	drawQuadIndexed();
	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);
}

// ---------------------------------------------------------------------------
// Minecraft-style bitmap font (from glyph_00.png, 16x16 grid of 16px cells).
// Per glyph we keep its ink bounding box (left, top, right, bottom) in cell
// pixels so we can crop to the actual drawn pixels (the glyphs are not square
// in the sheet -- most ink sits in the upper part of the 16px cell). The
// advance uses the rightmost ink column, like the reference menu.
// ---------------------------------------------------------------------------
float     g_charWidth[256];
int       g_glyphBox[256][4]; // l,t,r,b in cell pixels (b exclusive)
bool      g_widthsReady = false;

void computeCharWidths()
{
	// Re-read pixel data for widths. Use stbi to decode the font PNG again.
	const std::string dir = exeDir() + "bootassets/";
	int w = 0, h = 0, comp = 0;
	stbi_uc *px = stbi_load((dir + "glyph_00.png").c_str(), &w, &h, &comp, 4);
	if (px == nullptr)
	{
		for (int k = 0; k < 256; ++k)
		{
			g_charWidth[k] = 8.0f;
			g_glyphBox[k][0] = 0; g_glyphBox[k][1] = 0;
			g_glyphBox[k][2] = 8; g_glyphBox[k][3] = 8;
		}
		g_widthsReady = true;
		return;
	}
	for (int k = 0; k < 256; ++k)
	{
		const int charW = std::max(1, w / 16);
		const int charH = std::max(1, h / 16);
		const int cx = k % 16;
		const int cy = k / 16;
		const int base = cy * charH * w + cx * charW; // origin of the cell in px

		// Ink bounding box within the cell.
		int l = charW, t = charH, r = -1, b = -1;
		for (int py = 0; py < charH; ++py)
		{
			for (int lx = 0; lx < charW; ++lx)
			{
				const int a = px[(base + py * w + lx) * 4 + 3]; // alpha byte
				if (a > 16)
				{
					if (lx < l) l = lx;
					if (lx > r) r = lx;
					if (py < t) t = py;
					if (py > b) b = py;
				}
			}
		}

		if (r < 0) // blank glyph
		{
			l = charW / 2 - 1; t = 0; r = charW / 2 + 1; b = charH;
			g_charWidth[k] = 5.0f;
		}
		else
		{
			g_charWidth[k] = static_cast<float>(r - l + 1) + 2.0f; // ink width + 2px
		}
		g_glyphBox[k][0] = l;
		g_glyphBox[k][1] = t;
		g_glyphBox[k][2] = r + 1; // exclusive
		g_glyphBox[k][3] = b + 1; // exclusive
		if (k == 32)
			g_charWidth[k] = 8.0f;
	}
	stbi_image_free(px);
	g_widthsReady = true;
}

float charWidth(int c)
{
	if (!g_widthsReady)
		computeCharWidths();
	if (c < 0 || c > 255)
		c = '?';
	return g_charWidth[c];
}

// Pack RGBA into our 0xAABBGGRR layout (least-significant byte = R).
uint32_t mcColor(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
	return (uint32_t(a) << 24) | (uint32_t(b) << 16) | (uint32_t(g) << 8) | uint32_t(r);
}

// Draw a string using the Minecraft glyph sheet. Each glyph is a 16x16 cell
// scaled by `pixelScale` (so 1 = 16px cell) and coloured via a pre-tinted copy
// of the sheet (GL_REPLACE ignores the vertex colour). When `shadow` is true
// the glyphs are first drawn offset down/right in black for the classic
// Minecraft drop shadow. Returns the total width.
float drawMinecraftText(float x, float y, float pixelScale, const std::string &text,
                        uint32_t color, bool shadow)
{
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

	const BootTexture &textTex = (color == 0xffffffff) ? g_texFont : tintedFont(color);

	// Drop shadow pass (black glyphs offset by ~1 glyph-pixel).
	if (shadow && !text.empty())
	{
		const float shx = std::max(1.0f, pixelScale);
		const float shy = std::max(1.0f, pixelScale);
		const BootTexture &shadowTex = tintedFont(0xff000000);
		float scur = x + shx;
		for (char ch : text)
		{
			const int c = (unsigned char)ch;
			const int col = c % 16;
			const int row = c / 16;
			const float cw = charWidth(c);
			if (c != 32)
			{
				const int l = g_glyphBox[c][0], t = g_glyphBox[c][1];
				const float bw = (float)(g_glyphBox[c][2] - l);
				const float bh = (float)(g_glyphBox[c][3] - t);
				drawTexturedQuad(shadowTex, col * 16.0f + l, row * 16.0f + t, bw, bh,
				                 scur, y + shy + t * pixelScale, bw * pixelScale, bh * pixelScale);
			}
			scur += cw * pixelScale;
		}
	}

	float cur = x;
	for (char ch : text)
	{
		const int c = (unsigned char)ch;
		const int col = c % 16;
		const int row = c / 16;
		const float cw = charWidth(c);
		if (c != 32)
		{
			const int l = g_glyphBox[c][0], t = g_glyphBox[c][1];
			const float bw = (float)(g_glyphBox[c][2] - l);
			const float bh = (float)(g_glyphBox[c][3] - t);
			drawTexturedQuad(textTex, col * 16.0f + l, row * 16.0f + t, bw, bh,
			                 cur, y + t * pixelScale, bw * pixelScale, bh * pixelScale);
		}
		cur += cw * pixelScale;
	}

	glDisable(GL_BLEND);
	return cur - x;
}

float minecraftTextWidth(float pixelScale, const std::string &text)
{
	float w = 0;
	for (char ch : text)
		w += charWidth((unsigned char)ch) * pixelScale;
	return w;
}

// ---------------------------------------------------------------------------
// Drawing / boot screens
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

// Draw a subtle dark gradient/vignette over the panorama so the logo and text
// stay readable, like the original title screen overlay.
void drawVignette()
{
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	const int W = width(), H = height();
	// Top band (solid), then a scatter of transparency toward the middle.
	for (int i = 0; i < 6; ++i)
	{
		const int y0 = i * H / 6;
		const int y1 = (i + 1) * H / 6;
		const int alpha = 90 - i * 8; // ~90 at top fading
		fillRect(0, y0, W, y1, (uint32_t)(alpha << 24));
	}
	glDisable(GL_BLEND);
}

// Render the rotating panorama cube exactly like panorama.html. The reference
// draws one quad (in the XY plane at z=+1) six times, rotating it per face with
// FACE_ROT, under a global modelview `base = rotateX(180)*rotateX(12)*
// rotateY(-pan*2)`, with a 120° FOV perspective and NO depth test. Faces are
// drawn in order: back(0), right(1), left(2), front(3), bottom(4), top(5).
// Background: a rotating 3D panorama cube of the six faces, ported faithfully
// from panorama.html. It draws one unit quad (in the XY plane at z=+1) six
// times, rotating it per face with FACE_ROT, under a global modelview
// `base = rotateX(180)*rotateX(12)*rotateY(-pan*2)`, using a 120° FOV
// perspective (near 0.05, far 10) and no depth test / no back-face culling.
// The clock-face order matches the reference: back, right, left, front,
// bottom, top. Textures are row-flipped at upload (image-top sits at v=1), so
// the UV v-axis is inverted relative to the WebGL reference to keep sky on top.
float g_panTimer = 0.0f;

void drawPanoramaBackdrop()
{
	const int W = width(), H = height();
	const float yaw = -g_panTimer * 2.0f;

	// Projection: perspective(120°, aspect, near=0.05, far=10).
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	const float nearPlane = 0.05f, farPlane = 10.0f;
	const float top = nearPlane * 1.73205f; // tan(120/2 °)
	const float aspect = (float)W / (float)H;
	const float right = top * aspect;
	glFrustumf(-right, right, -top, top, nearPlane, farPlane);
	glMatrixMode(GL_MODELVIEW);

	// No depth test, no culling (the reference disables both; last-drawn wins).
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_CULL_FACE);

	glActiveTexture(GL_TEXTURE0);
	glClientActiveTexture(GL_TEXTURE0);
	glEnable(GL_TEXTURE_2D);
	glBindTexture(GL_TEXTURE_2D, 0);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
	glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisableClientState(GL_COLOR_ARRAY);

	// A single quad, corners in the XY plane at z=+1 (same as QUAD_POS). The
	// reference UV maps the texture corner (0,0) to this quad's (-1,-1);
	// because textures are row-flipped we use v=1 there so the image-top is up.
	const GLfloat verts[12] = { -1, -1, 1,   1, -1, 1,   1, 1, 1,   -1, 1, 1 };
	const GLfloat uvs[8]    = { 0, 1,  1, 1,  1, 0,  0, 0 };
	glVertexPointer(3, GL_FLOAT, 0, verts);
	glTexCoordPointer(2, GL_FLOAT, 0, uvs);

	// Draw order matches the reference: back, right, left, front, bottom, top.
	// With the camera inside the cube the six faces tile the whole view, so no
	// depth test is needed as long as every quad is triangulated completely.
	const GLfloat faceY[6] = { 0, 90, 180, -90, 0, 0 };  // rotY per face
	const GLfloat faceX[6] = { 0, 0, 0, 0, 90, -90 };    // rotX for bottom/top
	const int drawOrder[6] = { 0, 1, 2, 3, 4, 5 };

	for (int i = 0; i < 6; ++i)
	{
		const int face = drawOrder[i];

		// modelview = base * FACE_ROT(face), where
		// base = rotX(180) * rotX(12) * rotY(yaw). glRotatef post-multiplies the
		// current matrix, so issue base first and the face rotation last.
		glLoadIdentity();
		glRotatef(180.0f, 1.0f, 0.0f, 0.0f);
		glRotatef(12.0f, 1.0f, 0.0f, 0.0f);
		glRotatef(yaw, 0.0f, 1.0f, 0.0f);
		if (faceX[face] != 0.0f) glRotatef(faceX[face], 1.0f, 0.0f, 0.0f);
		else                     glRotatef(faceY[face], 0.0f, 1.0f, 0.0f);

		const BootTexture &b = g_texPanorama[face];
		glBindTexture(GL_TEXTURE_2D, b.id);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		drawQuadIndexed();
	}

	glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);
	glDisable(GL_TEXTURE_2D);
	glBindTexture(GL_TEXTURE_2D, 0);

	// Restore 2D ortho for the rest of the frame.
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glOrthof(0.0f, (float)W, (float)H, 0.0f, -1.0f, 1.0f);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();

	// Soft dark fade so the logo/text are readable without hiding the panorama.
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	fillRect(0, 0, W, H, 0x59000000);
	glDisable(GL_BLEND);
}

// Draw the stone MINECRAFT logo, cropped to its opaque bbox.
void drawLogo(int screenY)
{
	const int W = width();
	// mclogo.png: the stone MINECRAFT wordmark spans the top rows of the 256px
	// sheet, split into "MINEC" (x0..155, y0..44) and "RAFT" (x0..119, y45..89).
	// Scale as one block so the two halves sit flush, like the reference menu.
	const float scale = 2.0f;
	const float totalW = 274.0f * scale, totalH = 44.0f * scale;
	const float dx = W / 2.0f - totalW / 2.0f;
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	// MINEC
	drawTexturedQuad(g_texLogo, 0, 0, 155, 44,
	                 dx, (float)screenY, 155.0f * scale, 44.0f * scale);
	// RAFT
	drawTexturedQuad(g_texLogo, 0, 45, 119, 44,
	                 dx + 155.0f * scale, (float)screenY, 119.0f * scale, 44.0f * scale);
	glDisable(GL_BLEND);
}

// Draw a Minecraft-style button from gui.png. Button source rect is
// x=0..200, y=46 (normal) / 66 (hover) / 86 (disabled) on the 256px sheet.
void drawMinecraftButton(const char *text, int cx, int cy, int butW, int butH, bool hovered)
{
	const float srcY = hovered ? 66.0f : 46.0f;
	const float srcH = 20.0f;
	const int leftX = cx - butW / 2;
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	// Left half (0..100) and right half (200-100..200) scaled to keep corners.
	drawTexturedQuad(g_texGui, 0, srcY, 100, srcH, (float)leftX, (float)cy, butW / 2.0f, (float)butH);
	drawTexturedQuad(g_texGui, 100, srcY, 100, srcH, (float)(leftX + butW / 2), (float)cy, butW / 2.0f, (float)butH);
	glDisable(GL_BLEND);

	// Label: yellow when hovered/selected, grey otherwise (matches reference).
	const float scale = 2.5f;
	const uint32_t labelColor = hovered ? mcColor(255, 255, 160) : mcColor(224, 224, 224);
	float labelW = minecraftTextWidth(scale, text);
	drawMinecraftText(cx - labelW / 2, cy + (butH - 11.0f * scale) / 2, scale, text, labelColor, true);
}

void renderSourceSelect()
{
	const int W = width(), H = height();
	drawPanoramaBackdrop();

	const int logoY = std::max(30, H / 8);
	drawLogo(logoY);

	const int butW = 680, butH = 72;
	const int cx = W / 2;
	const int y0 = std::max(logoY + 250, H / 2 - 20);
	drawMinecraftButton("Internal  (app directory)", cx, y0, butW, butH, g_sel == 0);
	drawMinecraftButton(g_usbDetected ? "USB  (/tmp/usb/s*) - ready" : "USB  (/tmp/usb/s*) - no drive",
	                    cx, y0 + butH + 24, butW, butH, g_sel == 1);

	const float hintY = y0 + butH * 2 + 110;
	drawMinecraftText(cx - minecraftTextWidth(1.6f, "A / X : confirm    left/right : move    B / Start : quit") / 2,
	                  hintY, 1.6f, "A / X : confirm    left/right : move    B / Start : quit", 0xffffffff, true);
}

void renderWaiting()
{
	const int W = width(), H = height();
	drawPanoramaBackdrop();

	const int logoY = std::max(30, H / 9);
	drawLogo(logoY);

	const bool have = fileExists(sourcePakPath(g_sourceDir));
	const int upState = g_server.uploadState.load();
	const float y1 = logoY + 240;
	drawMinecraftText(W / 2 - minecraftTextWidth(3.0f, "waiting for an assets.pak") / 2,
	                  y1, 3.0f, "waiting for an assets.pak", 0xffffffff, true);

	std::string st;
	uint32_t stColor = 0xffffffff; // white
	if (upState == 1)
	{
		// Receiving: tell the user to wait (no percentage; it rendered buggy on
		// the webOS font).
		st = "uploading... wait";
		stColor = mcColor(255, 255, 160); // yellow
	}
	else if (upState == 2)
	{
		st = "Done! You can restart the app now!";
		stColor = mcColor(127, 255, 127); // green
	}
	else if (upState == 3)
	{
		st = "upload failed - try again";
		stColor = mcColor(255, 85, 85); // red
	}
	else
	{
		st = have ? "assets.pak present - press Restart" : "assets.pak missing";
		stColor = have ? mcColor(127, 255, 127) : mcColor(255, 85, 85);
	}
	drawMinecraftText(W / 2 - minecraftTextWidth(2.0f, st) / 2,
	                  y1 + 60, 2.0f, st, stColor, true);

	if (g_server.port > 0)
	{
		char url[160];
		snprintf(url, sizeof(url), "http://<tv-ip>:%d   (upload assets.pak)", g_server.port);
		drawMinecraftText(W / 2 - minecraftTextWidth(1.6f, url) / 2,
		                  y1 + 120, 1.6f, url, 0xffeeeeee, true);
	}

	const int butW = 340, butH = 72;
	const int cx = W / 2;
	const int yb = y1 + 220;
	drawMinecraftButton("Restart", cx - 190, yb, butW, butH, g_sel == 0);
	drawMinecraftButton("Quit", cx + 190, yb, butW, butH, g_sel == 1);

	const float hintY = yb + butH + 60;
	drawMinecraftText(cx - minecraftTextWidth(1.6f, "A / X : select    left/right : move    B / Start : quit") / 2,
	                  hintY, 1.6f, "A / X : select    left/right : move    B / Start : quit", 0xffffffff, true);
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

// The boot screen draws every quad with GL_REPLACE and never needs the
// vertex-colour tint, while the game's renderer relies on the ES 1.x default
// GL_MODULATE (texture * vertex colour) for everything tinted: the darkened
// GUI background (0x404040 over /gui/background.png), gui.png button states,
// biome colours, etc. When the game auto-starts in the same process right
// after the boot screen, the REPLACE mode stayed behind and every vertex
// colour in the game was ignored -- the menu background showed the raw dirt
// texture at full brightness. When the app was restarted instead (assets.pak
// already present), the context was fresh and MODULATE was the default, so
// only the auto-start path was affected.
//
// Hand the GL context back to the game in its expected initial state.
static void restoreGlStateForGame()
{
	for (int i = 0; i < 2; ++i)
	{
		const GLenum unit = static_cast<GLenum>(GL_TEXTURE0 + i);
		glActiveTexture(unit);
		glClientActiveTexture(unit);
		glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
		glDisable(GL_TEXTURE_2D);
		glBindTexture(GL_TEXTURE_2D, 0);
		glDisableClientState(GL_TEXTURE_COORD_ARRAY);
	}
	glActiveTexture(GL_TEXTURE0);
	glClientActiveTexture(GL_TEXTURE0);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_NORMAL_ARRAY);
	glDisableClientState(GL_VERTEX_ARRAY);
	glDisable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_CULL_FACE);
	glDisable(GL_ALPHA_TEST);
	glDisable(GL_FOG);
	glDisable(GL_LIGHTING);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glDepthMask(GL_TRUE);
	glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	// Every call above went straight to GL behind the render backend's state
	// cache. Without this the backend still believes the boot screen's texture
	// bindings, client-array enables and active texture unit are in effect, so
	// the first in-world draws (compact terrain uses GL_SHORT positions,
	// brightness on unit 1 and a colour array) reuse stale state.
	webos::render::invalidateStateCaches();
	while (glGetError() != GL_NO_ERROR) {}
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

	// Load the bundled boot-screen assets (panorama, logo, buttons, font) once.
	if (!g_texturesLoaded)
	{
		loadBootTextures();
		computeCharWidths();
		// Pre-create the tinted glyph textures up-front, outside the render
		// frame. Creating GPU textures lazily mid-frame is unreliable on this
		// panel (it left the button text invisible), so bake them here once.
		tintedFont(0xff000000);                     // black drop shadow
		tintedFont(mcColor(224, 224, 224));         // button label (unselected)
		tintedFont(mcColor(255, 255, 160));         // button label (hovered/selected)
		tintedFont(mcColor(127, 255, 127));         // waiting: green status
		tintedFont(mcColor(255, 85, 85));           // waiting: red status
	}

	const std::string usbFound = findUsbSource();
	g_usbDetected = usbFound.empty() ? 0 : 1;

	// Auto-detect an existing assets.pak: if it is already there (in the app
	// directory or on USB) load the game straight away. If not, show the
	// splash/waiting screen (the HTTP upload server starts in the loop below).
	if (fileExists(sourcePakPath(exeDir())))
	{
		g_sourceDir = exeDir();
		g_sourceIsUsb = false;
		log("boot: assets.pak found in %s, starting game", g_sourceDir.c_str());
		restoreGlStateForGame();
		return true;
	}
	if (!usbFound.empty() && fileExists(sourcePakPath(usbFound)))
	{
		g_sourceDir = usbFound;
		g_sourceIsUsb = true;
		log("boot: assets.pak found on USB (%s), starting game", g_sourceDir.c_str());
		restoreGlStateForGame();
		return true;
	}
	g_sourceDir = exeDir();
	g_sourceIsUsb = false;
	g_phase = Phase::Waiting; // splash/waiting screen (upload assets.pak)

	bool started = false;
	bool autoStartArmed = false;
	Uint32 doneAt = 0;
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

		// Auto-load: as soon as an assets.pak is detected in the chosen source
		// (e.g. just uploaded through the web page), start the game. Keep the
		// "Done!" message visible for a moment first.
		if (g_phase == Phase::Waiting && fileExists(sourcePakPath(g_sourceDir)))
		{
			if (!autoStartArmed)
			{
				autoStartArmed = true;
				doneAt = SDL_GetTicks();
				g_server.stop();
			}
			else if (SDL_GetTicks() - doneAt >= 1500)
			{
				started = true;
				break;
			}
		}

		screenClear();
		if (g_phase == Phase::SourceSelect)
			renderSourceSelect();
		else
			renderWaiting();
		presentFrame();

		// Advance the panorama rotation (roughly real-time; ~16ms per frame).
		g_panTimer += 1.0f / 60.0f;
		SDL_Delay(16);
	}

	g_server.stop();
	restoreGlStateForGame();
	return started;
}

} // namespace webos

#endif // WEBOS_PLATFORM