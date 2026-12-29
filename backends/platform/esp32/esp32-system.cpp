/* ScummVM - Graphic Adventure Engine
 *
 * ScummVM is the legal property of its developers, whose names
 * are too numerous to list here. Please refer to the COPYRIGHT
 * file distributed with this source distribution.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

// The ScummVM backend of the esp-cpp emulators (tab5-emu): an OSystem whose
// screen, sound and input are the board's (BoxEmu), and the functions its
// cart uses to run one game (include/scummvm_port.hpp). The engine runs in
// its own task; the cart parks it (in pollEvent() / delayMillis() /
// updateScreen()) for its pause menu, and saves / loads there.

#define FORBIDDEN_SYMBOL_ALLOW_ALL

#include <sdkconfig.h>
#include "common/scummsys.h"

#include "backends/events/default/default-events.h"
#include "backends/fs/posix/posix-fs-factory.h"
#include "backends/fs/posix/posix-fs.h"
#include "backends/keymapper/hardware-input.h"
#include "backends/keymapper/keymap.h"
#include "backends/keymapper/keymapper.h"
#include "backends/mixer/mixer.h"
#include "backends/modular-backend.h"
#include "backends/platform/esp32/esp32-graphics.h"
#include "backends/saves/default/default-saves.h"
#include "backends/timer/default/default-timer.h"
#include "audio/mixer_intern.h"
#include "base/plugins.h"
#include "common/config-manager.h"
#include "common/events.h"
#include "common/fs.h"
#include "common/keyboard.h"
#include "common/memstream.h"
#include "common/mutex.h"
#include "common/queue.h"
#include "common/savefile.h"
#include "engines/engine.h"
#include "audio/musicplugin.h"
#include "graphics/cursorman.h"
#include "graphics/fontman.h"
#include "gui/gui-manager.h"
#include "engines/metaengine.h"
#include "engines/advancedDetector.h"
#include "common/debug-channels.h"
#include "common/osd_message_queue.h"
#include "graphics/yuv_to_rgb.h"

#include <atomic>
#include <csetjmp>
#include <cstdio>
#include <ctime>
#include <pthread.h>
#include <string>
#include <sys/time.h>

#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#if defined(EMU_SDK_CORE_BUILD)
// built as an emulator-SDK core file (esp-cpp/emu-sdk, on its compat layer):
// its tasks are the SDK's
#include "emu/sdk.hpp"
#endif

#include "box-emu.hpp"
#include "scummvm_port.hpp"

// esp32-alloc.cpp
bool scummvm_arena_begin(void *block, size_t size);
void scummvm_arena_stop();
size_t scummvm_arena_end();

namespace {

constexpr uint kSampleRate = 22050;
constexpr uint kMixSamples = 512; // per mixCallback(), stereo frames

#if defined(EMU_SDK_CORE_BUILD)
// (a core has a few SDK mutexes only, and ScummVM makes many: pthread ones,
// which the SDK keeps track of without a limit; made and destroyed outright:
// std::recursive_mutex never destroys its pthread mutex, whose lock the
// firmware made on first use)
class FreeRtosMutex : public Common::MutexInternal {
public:
	FreeRtosMutex() {
		pthread_mutexattr_t attr;
		pthread_mutexattr_init(&attr);
		pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
		pthread_mutex_init(&_m, &attr);
		pthread_mutexattr_destroy(&attr);
	}
	~FreeRtosMutex() override { pthread_mutex_destroy(&_m); }
	bool lock() override { return pthread_mutex_lock(&_m) == 0; }
	bool unlock() override { return pthread_mutex_unlock(&_m) == 0; }

private:
	pthread_mutex_t _m;
};
#else
class FreeRtosMutex : public Common::MutexInternal {
public:
	FreeRtosMutex() : _m(xSemaphoreCreateRecursiveMutex()) {}
	~FreeRtosMutex() override { vSemaphoreDelete(_m); }
	bool lock() override { return xSemaphoreTakeRecursive(_m, portMAX_DELAY) == pdTRUE; }
	bool unlock() override { return xSemaphoreGiveRecursive(_m) == pdTRUE; }

private:
	SemaphoreHandle_t _m;
};
#endif

// Saves go to the file the cart names for the slot (redirected for the
// duration of one save / load) and to the savepath otherwise (the engine's
// own lists). Only the game's state file goes to the slot's: the engine's
// name for it, getSaveStateName(slot). The other files a game writes with it
// (Myst's metadata, myst-001.mym next to myst-001.mys) are left out then: the
// slot is one file, and the state is all a game needs to load.
class Esp32SaveFileManager : public DefaultSaveFileManager {
public:
	Common::String redirect;
	int redirectSlot = -1;
	/// the file the next load of the state in `loadOnceSlot` reads (a game
	/// started to load a state)
	Common::String loadOnce;
	int loadOnceSlot = -1;
	/// what became of the redirected state file: a game may write it a while
	/// after it was asked to (SCUMM: at its loop's next turn)
	enum class Written { NOT_YET, OK, FAILED };
	Written written = Written::NOT_YET;
	/// the game runs on until then: only its state is redirected, what else it
	/// reads and writes is its own business
	bool stateOnly = false;
	/// a state that was asked for and not written in time: written later, it goes
	/// nowhere (not over the player's own save in that slot of the game)
	int lateSlot = -1;

	void beginRedirect(const char *path, int slot) {
		redirect = path;
		redirectSlot = slot;
		written = Written::NOT_YET;
		stateOnly = false;
		lateSlot = -1;
	}
	void endRedirect() {
		redirect.clear();
		redirectSlot = -1;
	}
	void endRedirectLate() {
		lateSlot = redirectSlot;
		endRedirect();
	}

	Common::InSaveFile *openForLoading(const Common::String &filename) override {
		if (!loadOnce.empty() && isStateFile(filename, loadOnceSlot)) {
			Common::FSNode node{Common::Path(loadOnce, '/')};
			loadOnce.clear();
			return node.exists() ? node.createReadStream() : nullptr;
		}
		if (!isRedirected(filename))
			return DefaultSaveFileManager::openForLoading(filename);
		if (!isStateFile(filename, redirectSlot))
			return nullptr;
		Common::FSNode node{Common::Path(redirect, '/')};
		return node.exists() ? node.createReadStream() : nullptr;
	}
	Common::OutSaveFile *openForSaving(const Common::String &filename, bool compress) override {
		if (!isRedirected(filename)) {
			if (!isStateFile(filename, lateSlot))
				return DefaultSaveFileManager::openForSaving(filename, compress);
			lateSlot = -1;
			return new Common::OutSaveFile(new Common::MemoryWriteStreamDynamic(DisposeAfterUse::YES));
		}
		if (!isStateFile(filename, redirectSlot))
			return new Common::OutSaveFile(new Common::MemoryWriteStreamDynamic(DisposeAfterUse::YES));
		Common::FSNode node{Common::Path(redirect, '/')};
		Common::SeekableWriteStream *s = node.createWriteStream(false);
		written = Written::FAILED; // (until the game has closed it, without an error)
		return s ? new SlotFile(s, *this) : nullptr;
	}
	bool exists(const Common::String &filename) override {
		if (!isRedirected(filename))
			return DefaultSaveFileManager::exists(filename);
		return isStateFile(filename, redirectSlot) && Common::FSNode(Common::Path(redirect, '/')).exists();
	}

private:
	class SlotFile : public Common::OutSaveFile {
	public:
		SlotFile(Common::WriteStream *s, Esp32SaveFileManager &saves) : OutSaveFile(s), _saves(saves) {}
		void finalize() override {
			OutSaveFile::finalize();
			_saves.written = err() ? Written::FAILED : Written::OK;
		}

	private:
		Esp32SaveFileManager &_saves;
	};

	bool isRedirected(const Common::String &filename) const {
		return !redirect.empty() && (!stateOnly || isStateFile(filename, redirectSlot));
	}
	static bool isStateFile(const Common::String &filename, int slot) {
		return g_engine && slot >= 0 && filename.equalsIgnoreCase(g_engine->getSaveStateName(slot));
	}
};

class Esp32MixerManager : public MixerManager {
public:
	void init() override {
		_mixer = new Audio::MixerImpl(kSampleRate, true, kMixSamples);
		_mixer->setReady(true);
	}
	void suspendAudio() override { _audioSuspended = true; }
	int resumeAudio() override {
		if (!_audioSuspended)
			return -2;
		_audioSuspended = false;
		return 0;
	}
	bool suspended() const { return _audioSuspended; }
	Audio::MixerImpl *mixer() { return _mixer; }
};

} // namespace

class OSystem_Esp32 : public ModularMixerBackend, public ModularGraphicsBackend, Common::EventSource {
public:
	OSystem_Esp32() { _fsFactory = new POSIXFilesystemFactory(); }
	~OSystem_Esp32() override {
		vSemaphoreDelete(requestDone);
		vSemaphoreDelete(_logMutex);
	}

	void initBackend() override {
		_startUs = esp_timer_get_time();
		_timerManager = new DefaultTimerManager();
		_eventManager = new DefaultEventManager(this);
		_savefileManager = new Esp32SaveFileManager();
		_graphicsManager = new Esp32GraphicsManager();
		_mixerManager = new Esp32MixerManager();
		_mixerManager->init();
		BaseBackend::initBackend();
	}

	// the keymapper's inputs: a mouse (the touch screen, a USB mouse, the
	// pad's pointer), a keyboard, and a joystick (the pad, in the games that
	// take one: setPadJoystick())
	Common::HardwareInputSet *getHardwareInputSet() override {
		using namespace Common;
		CompositeHardwareInputSet *inputs = new CompositeHardwareInputSet();
		inputs->addHardwareInputSet(new MouseHardwareInputSet(defaultMouseButtons));
		inputs->addHardwareInputSet(new KeyboardHardwareInputSet(defaultKeys, defaultModifiers));
		inputs->addHardwareInputSet(new JoystickHardwareInputSet(defaultJoystickButtons, defaultJoystickAxes));
		return inputs;
	}

	// (the screen is a touch screen, which the touch points on directly:
	// Rebel Assault aims at the touch then, and a double tap skips a video;
	// not while a USB mouse is plugged in, which moves the pointer as a mouse
	// does; the virtual keyboard is the pad's letter picker,
	// pollVirtualKeyboard())
	bool hasFeature(Feature f) override {
		if (f == kFeatureTouchscreen)
			return !BoxEmu::get().usb_mouse_present();
		return f == kFeatureVirtualKeyboard || ModularGraphicsBackend::hasFeature(f);
	}
	// (a game shows the virtual keyboard while it wants typing: Rebel Assault
	// II's pilot name and chapter passwords, SCUMM's text input)
	void setFeatureState(Feature f, bool enable) override {
		if (f == kFeatureVirtualKeyboard) {
			if (enable && !_vkbdRequested)
				_vkbdOpens++; // (closed and opened again before the next poll: a new field all the same)
			_vkbdRequested = enable;
		} else
			ModularGraphicsBackend::setFeatureState(f, enable);
	}
	bool getFeatureState(Feature f) override {
		if (f == kFeatureVirtualKeyboard)
			return _vkbdRequested;
		return ModularGraphicsBackend::getFeatureState(f);
	}
	/// The game's gone: the save manager with it, for its list of the saves'
	/// directory is in the game's arena (SCUMM looks there as a state is loaded)
	void renewSaves() {
		delete _savefileManager;
		_savefileManager = new Esp32SaveFileManager();
	}
	/// The game's gone: no virtual keyboard any more
	void endVirtualKeyboard() {
		_vkbdRequested = _vkbdOpen = false;
		_vkbdOpensSeen = _vkbdOpens;
		_vkbdTaken = 0;
		_vkbdChars = 0;
	}

	/// The pad as a joystick (its buttons, d-pad, left stick and triggers as
	/// ScummVM's joystick events, for the game's keymaps: JOY_A, JOY_UP,
	/// JOY_LEFT_STICK_X-, ...) instead of the pointer: for the games made
	/// for one (padJoystickGame())
	void setPadJoystick(bool on) {
		releasePad();
		_padJoystick = on;
		memset(_joyAxes, 0, sizeof(_joyAxes)); // (the next game's sticks start in the middle)
	}

	Esp32GraphicsManager *graphics() { return (Esp32GraphicsManager *)_graphicsManager; }
	Esp32MixerManager *mixerManager() { return (Esp32MixerManager *)_mixerManager; }
	Esp32SaveFileManager *saves() { return (Esp32SaveFileManager *)_savefileManager; }

	bool pollEvent(Common::Event &event) override;

	Common::MutexInternal *createMutex() override { return new FreeRtosMutex(); }
	uint32 getMillis(bool skipRecord = false) override { return (uint32)((esp_timer_get_time() - _startUs) / 1000); }
	void delayMillis(uint msecs) override;
	void getTimeAndDate(TimeDate &td, bool skipRecord = false) const override {
		time_t now = time(nullptr);
		struct tm t;
		localtime_r(&now, &t);
		td.tm_sec = t.tm_sec;
		td.tm_min = t.tm_min;
		td.tm_hour = t.tm_hour;
		td.tm_mday = t.tm_mday;
		td.tm_mon = t.tm_mon;
		td.tm_year = t.tm_year;
		td.tm_wday = t.tm_wday;
	}
	// Engines quit with this and expect the process to end (desktop
	// backends exit()): it jumps back to the engine task's start, which
	// deletes the engine
	void quit() override;
	// (the console is slow: a message an engine repeats every frame, or every
	// row of one, would hold the game up, so repeats are counted instead)
	void logMessage(LogMessageType::Type type, const char *message) override {
		xSemaphoreTake(_logMutex, portMAX_DELAY); // (the audio task logs too)
		if (strncmp(_lastLog, message, sizeof(_lastLog)) == 0) {
			_logRepeats++;
			xSemaphoreGive(_logMutex);
			return;
		}
		if (_logRepeats)
			printf("(repeated %u times)\n", _logRepeats);
		_logRepeats = 0;
		Common::strlcpy(_lastLog, message, sizeof(_lastLog));
		fputs(message, stdout);
		xSemaphoreGive(_logMutex);
	}
	void addSysArchivesToSearchSet(Common::SearchSet &s, int priority) override {}
	Common::Path getDefaultConfigFileName() override { return Common::Path("/sdcard/saves/scummvm.ini", '/'); }

	/// The engine's safe points: timers, the cart's requests (pause / save / load)
	void service();
	/// The save that was asked for is over, written or not
	void endSave();

	// requests from the cart (another task), served on the engine task
	std::atomic<bool> pauseRequested{false};
	std::atomic<bool> quitRequested{false};
	std::atomic<bool> parked{false};
	enum class Request { NONE, SAVE };
	std::atomic<Request> request{Request::NONE};
	char requestPath[256] = {}; // (not a std::string: it would be in the game's arena, and outlive it)
	int requestSlot = 0;
	uint32 _requestSinceMs = 0; // (when the request came)
	bool _saveAsked = false;    // (the game was, and has not written the file yet)
	bool requestOk = false;
	SemaphoreHandle_t requestDone = xSemaphoreCreateBinary();
	bool _quit = false;

	/// The events still queued when a game ends, here and in the event
	/// manager, dropped: their list nodes are in the game's arena, which goes
	/// with it (the next game, a Load's, would free them)
	void dropEvents() {
		_dropping = true; // (pollEvent() gives the manager nothing new)
		Common::Event e;
		while (getEventManager()->pollEvent(e)) {
		}
		_dropping = false;
		while (!_events.empty())
			_events.pop();
	}

private:
	// (not a Common::Mutex: that asks g_system, which isn't set while this is made)
	SemaphoreHandle_t _logMutex = xSemaphoreCreateMutex();
	char _lastLog[160] = {}; // (not a String: those go with the game's arena)
	uint _logRepeats = 0;

	void pollInput();
	void pollJoystick(const GamepadState &pad, int lx, int ly, int rx, int ry);
	void pollKeyboard();
	void pollVirtualKeyboard(uint16_t buttons, uint32 now);
	// a key typed: pressed and let go
	void typeKey(Common::KeyCode code, uint16 ascii, byte flags = 0) {
		pushKey(Common::EVENT_KEYDOWN, code, ascii, flags);
		pushKey(Common::EVENT_KEYUP, code, ascii, flags);
	}
	void typePickerChar(int index);
	void releasePad();
	void pushJoyButton(bool down, Common::JoystickButton button) {
		Common::Event e;
		e.type = down ? Common::EVENT_JOYBUTTON_DOWN : Common::EVENT_JOYBUTTON_UP;
		e.joystick.button = button;
		_events.push(e);
	}
	void pushJoyAxis(Common::JoystickAxis axis, int16 position) {
		Common::Event e;
		e.type = Common::EVENT_JOYAXIS_MOTION;
		e.joystick.axis = axis;
		e.joystick.position = position;
		_events.push(e);
	}
	void pushMouse(Common::EventType type) {
		Common::Event e;
		e.type = type;
		e.mouse = Common::Point(graphics()->mouseX(), graphics()->mouseY());
		_events.push(e);
	}
	void pushKey(Common::EventType type, Common::KeyCode code, uint16 ascii, byte flags) {
		Common::Event e;
		e.type = type;
		e.kbd = Common::KeyState(code, ascii, flags);
		_events.push(e);
	}
	void moveMouseTo(int x, int y) {
		if (x == graphics()->mouseX() && y == graphics()->mouseY())
			return;
		graphics()->warpMouse(x, y);
		pushMouse(Common::EVENT_MOUSEMOVE);
	}

	int64_t _startUs = 0;
	Common::Queue<Common::Event> _events;
	bool _dropping = false;
	uint32 _lastInputMs = 0;
	// input state (to generate press / release events)
	int _touchFingers = 0;
	bool _touchRight = false;
	uint16_t _pad = 0;
	uint8_t _mouseButtons = 0;
	uint8_t _keys[32] = {};
	float _padMouseX = 0, _padMouseY = 0, _padSpeed = 0;
	bool _padJoystick = false;
	uint16_t _padHeld = 0;  // held as the game started or resumed: not the game's until let go
	int16 _joyAxes[6] = {}; // (the sticks' x and y, the triggers, as sent)
	// the pad as the virtual keyboard's letter picker (pollVirtualKeyboard())
	bool _vkbdRequested = false;  // (the game's setFeatureState())
	bool _vkbdOpen = false;       // (the picker's view of it: opened / closed in pollInput())
	uint32 _vkbdOpens = 0;        // (times the game opened it)
	uint32 _vkbdOpensSeen = 0;    // (... as the picker last saw)
	bool _vkbdKeyboard = false;   // a USB keyboard typed meanwhile: the pad is the pad again
	uint16_t _vkbdPrev = 0xFFFF;  // the pad's buttons at the last poll (0xFFFF: held ones don't count)
	uint16_t _vkbdTaken = 0;      // the presses the picker took: not the game's, until let go
	int _vkbdChars = 0;           // the characters it typed (up / down change the last one)
	uint8_t _vkbdIndex[32] = {};  // (their places in kPickerChars)
	uint32 _vkbdRepeatMs = 0;     // when a held up / down goes on
};

static OSystem_Esp32 *s_system = nullptr;

static jmp_buf s_quitJump;
static TaskHandle_t s_quitJumpTask = nullptr;

void OSystem_Esp32::quit() {
	_quit = true;
	if (s_quitJumpTask && xTaskGetCurrentTaskHandle() == s_quitJumpTask)
		longjmp(s_quitJump, 1);
}

void OSystem_Esp32::delayMillis(uint msecs) {
	service();
	graphics()->updateScreen(); // a frame that was rate limited away
	vTaskDelay(pdMS_TO_TICKS(MAX<uint>(msecs, 1)));
}

bool OSystem_Esp32::pollEvent(Common::Event &event) {
	if (_dropping)
		return false;
	service();
	pollInput();
	if (_events.empty())
		return false;
	event = _events.pop();
	return true;
}

void OSystem_Esp32::endSave() {
	if (_saveAsked && saves()->written == Esp32SaveFileManager::Written::NOT_YET)
		saves()->endRedirectLate();
	else
		saves()->endRedirect();
	_saveAsked = false;
}

void OSystem_Esp32::service() {
	((DefaultTimerManager *)getTimerManager())->checkTimers();
	// (an intro may only delay, never poll: quit from here as well)
	if (quitRequested.exchange(false))
		quit();
	if (_saveAsked && request == Request::NONE)
		endSave(); // (nobody waits for it any more)
	if (!pauseRequested) {
		if (graphics()->held())
			graphics()->releaseHold();
		return;
	}
	// park (the cart's pause menu is up): the engine is paused, its sound
	// stops; saves and loads requested meanwhile are done here. The menu has the
	// display, also while the game runs on for a save
	graphics()->hold();
	{
		PauseToken token = g_engine ? g_engine->pauseEngine() : PauseToken();
		parked = true;
		while (pauseRequested && !quitRequested) {
			const Request r = request.load();
			// (a game saves at some moments only, e.g. Star Trek while it
			// waits for input: not one here, it runs on to the next place it
			// parks, and the save is tried there; for 2 s at most)
			if (r != Request::NONE && !_saveAsked && g_engine && !g_engine->canSaveGameStateCurrently() &&
			    getMillis() - _requestSinceMs < 2000)
				break;
			if (r != Request::NONE) {
				if (!_saveAsked) {
					saves()->beginRedirect(requestPath, requestSlot);
					// (the game's own rules: not during a cutscene, etc.)
					_saveAsked = g_engine && g_engine->canSaveGameStateCurrently() &&
					             g_engine->saveGameState(requestSlot, Common::String::format("Slot %d", requestSlot)).getCode() == Common::kNoError;
				}
				// (SCUMM only takes note of it, and saves at its loop's next
				// turn: it runs on until the file is written, 5 s at most)
				if (_saveAsked && saves()->written == Esp32SaveFileManager::Written::NOT_YET &&
				    getMillis() - _requestSinceMs < 5000) {
					saves()->stateOnly = true;
					break;
				}
				requestOk = _saveAsked && saves()->written == Esp32SaveFileManager::Written::OK;
				endSave();
				request = Request::NONE;
				xSemaphoreGive(requestDone);
			}
			vTaskDelay(pdMS_TO_TICKS(10));
		}
		parked = false;
	}
	if (quitRequested.exchange(false))
		quit();
	// the menu drew over the frame and set its own palette
	if (!pauseRequested)
		graphics()->releaseHold();
	// input made in the menu doesn't reach the game; what was held when it
	// opened was let go in it: the game gets that release (Myst's clicks
	// last from button down to up)
	if (_touchFingers > 0)
		pushMouse(_touchRight ? Common::EVENT_RBUTTONUP : Common::EVENT_LBUTTONUP);
	_touchRight = false;
	releasePad();
	_touchFingers = BoxEmu::get().touch_pointer(false).fingers;
}

// What the pad holds, let go (it was held while the menu was up, or the pad
// changes from pointer to joystick); its next state counts from then on
void OSystem_Esp32::releasePad() {
	_vkbdPrev = 0xFFFF;
	_vkbdTaken = 0;
	if (_pad != 0xFFFF && _padJoystick) {
		pollJoystick(GamepadState(), 0, 0, 0, 0);
	} else if (_pad != 0xFFFF) {
		GamepadState held;
		held.buttons = _pad;
		if (held.a) pushMouse(Common::EVENT_LBUTTONUP);
		if (held.b) pushMouse(Common::EVENT_RBUTTONUP);
		if (held.start) pushKey(Common::EVENT_KEYUP, Common::KEYCODE_ESCAPE, 27, 0);
		if (held.select) pushKey(Common::EVENT_KEYUP, Common::KEYCODE_SPACE, ' ', 0);
	}
	_pad = 0xFFFF;
}

void OSystem_Esp32::pollJoystick(const GamepadState &pad_, int lx, int ly, int rx, int ry) {
	using namespace Common;
	static const JoystickButton kButtons[] = {
		// (in GamepadState::Button's order: A B X Y SELECT START UP DOWN LEFT RIGHT L R)
		JOYSTICK_BUTTON_A, JOYSTICK_BUTTON_B, JOYSTICK_BUTTON_X, JOYSTICK_BUTTON_Y,
		JOYSTICK_BUTTON_BACK, JOYSTICK_BUTTON_START, JOYSTICK_BUTTON_DPAD_UP, JOYSTICK_BUTTON_DPAD_DOWN,
		JOYSTICK_BUTTON_DPAD_LEFT, JOYSTICK_BUTTON_DPAD_RIGHT, JOYSTICK_BUTTON_LEFT_SHOULDER,
		JOYSTICK_BUTTON_RIGHT_SHOULDER};
	// (a trigger sets its shoulder button too: it's the trigger's axis alone)
	GamepadState pad = pad_;
	if (pad.l2)
		pad.l = 0;
	if (pad.r2)
		pad.r = 0;
	const uint16_t changed = pad.buttons ^ _pad;
	for (uint i = 0; i < ARRAYSIZE(kButtons); i++) {
		if ((changed >> i) & 1)
			pushJoyButton((pad.buttons >> i) & 1, kButtons[i]);
	}
	// the sticks (a dead zone in their middle) and the triggers (pressed or not)
	auto stick = [](int v) -> int16 { return ABS(v) < 4096 ? 0 : (int16)CLIP(v, -32767, 32767); };
	const int16 now[6] = {stick(lx), stick(ly), stick(rx), stick(ry), (int16)(pad.l2 ? JOYAXIS_MAX : 0),
	                      (int16)(pad.r2 ? JOYAXIS_MAX : 0)};
	static const JoystickAxis kAxes[6] = {JOYSTICK_AXIS_LEFT_STICK_X, JOYSTICK_AXIS_LEFT_STICK_Y,
	                                      JOYSTICK_AXIS_RIGHT_STICK_X, JOYSTICK_AXIS_RIGHT_STICK_Y,
	                                      JOYSTICK_AXIS_LEFT_TRIGGER, JOYSTICK_AXIS_RIGHT_TRIGGER};
	for (int i = 0; i < 6; i++) {
		const int16 was = _joyAxes[i];
		// (moves of less than 1/64 of the range aren't sent; the middle always is)
		if (now[i] == was || (now[i] != 0 && ABS(now[i] - was) < 512))
			continue;
		// (a half axis' action keeps its last value: the middle first, when the
		// stick goes over to the other half)
		if ((was > 0 && now[i] < 0) || (was < 0 && now[i] > 0))
			pushJoyAxis(kAxes[i], 0);
		pushJoyAxis(kAxes[i], now[i]);
		_joyAxes[i] = now[i];
	}
	_pad = pad.buttons;
}

// The virtual keyboard (a game asks for it with
// setFeatureState(kFeatureVirtualKeyboard, true), e.g. for a pilot's name):
// the pad picks letters, and types them as a keyboard would. As it opens it
// types an A; up / down change the last character typed to the next /
// previous one of A-Z 0-9 space (a backspace, then the new one; held: on and
// on); right types a new A after it; left is a backspace; A and START are
// Enter; B is Escape (a game with the pad as a joystick gets its own B: Rebel
// Assault II's menus take it for Escape). With no character of its own left
// to change, up / down / left are the game's (Rebel Assault II's chapter list
// asks for a password while it shows a locked chapter: up / down still move
// on there, once its A is deleted). A USB keyboard that types meanwhile has
// the pad back as it was.
static const char kPickerChars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 ";

void OSystem_Esp32::typePickerChar(int index) {
	const char c = kPickerChars[index];
	if (c >= 'A' && c <= 'Z')
		typeKey((Common::KeyCode)(Common::KEYCODE_a + (c - 'A')), c, Common::KBD_SHIFT);
	else if (c >= '0' && c <= '9')
		typeKey((Common::KeyCode)(Common::KEYCODE_0 + (c - '0')), c);
	else
		typeKey(Common::KEYCODE_SPACE, ' ');
}

void OSystem_Esp32::pollVirtualKeyboard(uint16_t buttons, uint32 now) {
	using Button = GamepadState::Button;
	auto bit = [](Button b) { return (uint16_t)(1u << (int)b); };
	const int count = (int)sizeof(kPickerChars) - 1;

	// opened or closed by the game since the last poll
	if (_vkbdRequested != _vkbdOpen || _vkbdOpens != _vkbdOpensSeen) {
		_vkbdOpen = _vkbdRequested;
		_vkbdOpensSeen = _vkbdOpens;
		_vkbdKeyboard = false;
		_vkbdChars = 0;
		// (an A to change, unless there's a keyboard to type with)
		if (_vkbdOpen && !BoxEmu::get().usb_keyboard_present()) {
			_vkbdIndex[0] = 0;
			typePickerChar(0);
			_vkbdChars = 1;
		}
	}

	if (_vkbdPrev == 0xFFFF)
		_vkbdPrev = buttons; // (held as it opened, or across the pause menu: not presses)
	const uint16_t pressed = buttons & ~_vkbdPrev;
	_vkbdPrev = buttons;
	_vkbdTaken &= buttons; // (let go: the game's again)
	if (!_vkbdOpen || _vkbdKeyboard)
		return;

	auto change = [&](int step) {
		uint8_t &i = _vkbdIndex[_vkbdChars - 1];
		i = (uint8_t)((i + step + count) % count);
		typeKey(Common::KEYCODE_BACKSPACE, Common::ASCII_BACKSPACE);
		typePickerChar(i);
	};
	auto take = [&](Button b) {
		if (!(pressed & bit(b)))
			return false;
		_vkbdTaken |= bit(b);
		return true;
	};
	const bool enterA = take(Button::A), enterStart = take(Button::START);
	if (enterA || enterStart)
		typeKey(Common::KEYCODE_RETURN, Common::ASCII_RETURN);
	if (!_padJoystick && take(Button::B))
		typeKey(Common::KEYCODE_ESCAPE, Common::ASCII_ESCAPE);
	if (take(Button::RIGHT) && _vkbdChars < (int)sizeof(_vkbdIndex)) {
		_vkbdIndex[_vkbdChars++] = 0;
		typePickerChar(0);
	}
	if (_vkbdChars > 0 && take(Button::LEFT)) {
		typeKey(Common::KEYCODE_BACKSPACE, Common::ASCII_BACKSPACE);
		_vkbdChars--;
	}
	if (_vkbdChars > 0) {
		const bool up = take(Button::UP), down = take(Button::DOWN);
		if (up != down) {
			change(up ? 1 : -1);
			_vkbdRepeatMs = now + 400; // (held: on after 0.4 s, then 8 a second)
		}
		const uint16_t held = _vkbdTaken & buttons & (bit(Button::UP) | bit(Button::DOWN));
		if (!up && !down && (held == bit(Button::UP) || held == bit(Button::DOWN)) && (int32)(now - _vkbdRepeatMs) >= 0) {
			change(held == bit(Button::UP) ? 1 : -1);
			_vkbdRepeatMs = now + 125;
		}
	}
}

// HID usage -> key code (US layout)
static Common::KeyCode hidToKey(int usage, uint16 &ascii, bool shift) {
	ascii = 0;
	if (usage >= 0x04 && usage <= 0x1D) {
		const char c = 'a' + (usage - 0x04);
		ascii = shift ? c - 32 : c;
		return (Common::KeyCode)(Common::KEYCODE_a + (usage - 0x04));
	}
	if (usage >= 0x1E && usage <= 0x27) {
		const int d = usage == 0x27 ? 0 : usage - 0x1E + 1;
		ascii = '0' + d;
		return (Common::KeyCode)(Common::KEYCODE_0 + d);
	}
	if (usage >= 0x3A && usage <= 0x45)
		return (Common::KeyCode)(Common::KEYCODE_F1 + (usage - 0x3A));
	switch (usage) {
	case 0x28: ascii = 13; return Common::KEYCODE_RETURN;
	case 0x29: ascii = 27; return Common::KEYCODE_ESCAPE;
	case 0x2A: ascii = 8; return Common::KEYCODE_BACKSPACE;
	case 0x2B: ascii = 9; return Common::KEYCODE_TAB;
	case 0x2C: ascii = ' '; return Common::KEYCODE_SPACE;
	case 0x2D: ascii = '-'; return Common::KEYCODE_MINUS;
	case 0x2E: ascii = '='; return Common::KEYCODE_EQUALS;
	case 0x33: ascii = ';'; return Common::KEYCODE_SEMICOLON;
	case 0x36: ascii = ','; return Common::KEYCODE_COMMA;
	case 0x37: ascii = '.'; return Common::KEYCODE_PERIOD;
	case 0x38: ascii = '/'; return Common::KEYCODE_SLASH;
	case 0x4F: return Common::KEYCODE_RIGHT;
	case 0x50: return Common::KEYCODE_LEFT;
	case 0x51: return Common::KEYCODE_DOWN;
	case 0x52: return Common::KEYCODE_UP;
	default: return Common::KEYCODE_INVALID;
	}
}

void OSystem_Esp32::pollInput() {
	const uint32 now = getMillis();
	if (now - _lastInputMs < 10)
		return;
	const uint32 dtMs = now - _lastInputMs;
	_lastInputMs = now;
	auto &emu = BoxEmu::get();
	Esp32GraphicsManager *gfx = graphics();
	const int w = gfx->activeWidth(), h = gfx->activeHeight();

	// touch: the screen is a pointer (tap = left click, two fingers = right
	// click), in the frame's pixels (the board knows where it shows it)
	const auto touch = emu.touch_pointer(false);
	const int fingers = touch.fingers;
	if (fingers > 0 && w > 0 && h > 0) {
		const auto [x, y] = emu.screen_to_frame(touch.x, touch.y, w, h);
		if (_touchFingers == 0)
			moveMouseTo(x, y);
		else if (!_touchRight)
			moveMouseTo(x, y); // drag
		if (_touchFingers == 0) {
			pushMouse(Common::EVENT_LBUTTONDOWN);
			_touchRight = false;
		} else if (fingers >= 2 && !_touchRight) {
			// a second finger turns the press into a right click
			pushMouse(Common::EVENT_LBUTTONUP);
			pushMouse(Common::EVENT_RBUTTONDOWN);
			_touchRight = true;
		}
	} else if (_touchFingers > 0) {
		pushMouse(_touchRight ? Common::EVENT_RBUTTONUP : Common::EVENT_LBUTTONUP);
		_touchRight = false;
	}
	_touchFingers = fingers;

	// USB mouse: relative motion, left / right buttons
	if (emu.usb_mouse_present()) {
		const auto m = emu.take_mouse_motion();
		if (m.dx || m.dy)
			moveMouseTo(CLIP(gfx->mouseX() + m.dx / 2, 0, w - 1), CLIP(gfx->mouseY() + m.dy / 2, 0, h - 1));
		const uint8_t changed = m.buttons ^ _mouseButtons;
		if (changed & 1)
			pushMouse(m.buttons & 1 ? Common::EVENT_LBUTTONDOWN : Common::EVENT_LBUTTONUP);
		if (changed & 2)
			pushMouse(m.buttons & 2 ? Common::EVENT_RBUTTONDOWN : Common::EVENT_RBUTTONUP);
		_mouseButtons = m.buttons;
	}

	// gamepad (USB pad, the keyboard's pad keys and the link's test control,
	// without the touch zones): the d-pad / stick moves the pointer, A = left
	// click, B = right click, START = Escape, SELECT = Space; or it is a
	// joystick (setPadJoystick())
	GamepadState pad = emu.gamepad_state();
	pad.buttons &= ~emu.touch_gamepad_state().buttons;
	if (_pad == 0xFFFF) {
		// just started or resumed: what's held isn't pressed for the game,
		// nor let go when it is
		_padHeld = pad.buttons;
		_pad = 0;
	}
	_padHeld &= pad.buttons;
	pad.buttons &= ~_padHeld;
	pollVirtualKeyboard(pad.buttons, now);
	pad.buttons &= ~_vkbdTaken;
	const auto axes = emu.gamepad_axes();
	if (_padJoystick) {
		pollJoystick(pad, axes.lx, axes.ly, axes.rx, axes.ry);
		pollKeyboard();
		return;
	}
	float vx = (pad.right ? 1.f : 0.f) - (pad.left ? 1.f : 0.f) + axes.lx / 32768.f;
	float vy = (pad.down ? 1.f : 0.f) - (pad.up ? 1.f : 0.f) + axes.ly / 32768.f;
	if (ABS(vx) < 0.15f)
		vx = 0;
	if (ABS(vy) < 0.15f)
		vy = 0;
	if (vx != 0 || vy != 0) {
		// accelerates from ~60 to ~240 px/s
		_padSpeed = MIN(_padSpeed + dtMs * 0.0004f, 0.24f);
		const float step = MAX(_padSpeed, 0.06f) * dtMs;
		_padMouseX = CLIP<float>(_padMouseX + vx * step, 0, w - 1);
		_padMouseY = CLIP<float>(_padMouseY + vy * step, 0, h - 1);
		moveMouseTo((int)_padMouseX, (int)_padMouseY);
	} else {
		_padSpeed = 0;
		_padMouseX = gfx->mouseX();
		_padMouseY = gfx->mouseY();
	}
	const uint16_t pressed = pad.buttons & ~_pad, released = _pad & ~pad.buttons;
	GamepadState p, r;
	p.buttons = pressed;
	r.buttons = released;
	if (p.a) pushMouse(Common::EVENT_LBUTTONDOWN);
	if (r.a) pushMouse(Common::EVENT_LBUTTONUP);
	if (p.b) pushMouse(Common::EVENT_RBUTTONDOWN);
	if (r.b) pushMouse(Common::EVENT_RBUTTONUP);
	if (p.start) pushKey(Common::EVENT_KEYDOWN, Common::KEYCODE_ESCAPE, 27, 0);
	if (r.start) pushKey(Common::EVENT_KEYUP, Common::KEYCODE_ESCAPE, 27, 0);
	if (p.select) pushKey(Common::EVENT_KEYDOWN, Common::KEYCODE_SPACE, ' ', 0);
	if (r.select) pushKey(Common::EVENT_KEYUP, Common::KEYCODE_SPACE, ' ', 0);
	_pad = pad.buttons;

	pollKeyboard();
}

// USB keyboard
void OSystem_Esp32::pollKeyboard() {
	auto &emu = BoxEmu::get();
	if (emu.usb_keyboard_present()) {
		const auto kb = emu.keyboard_state();
		auto down = [](const uint8_t *k, int u) { return (k[u >> 3] >> (u & 7)) & 1; };
		const bool shift = down(kb.keys, 0xE1) || down(kb.keys, 0xE5);
		byte flags = 0;
		if (shift)
			flags |= Common::KBD_SHIFT;
		if (down(kb.keys, 0xE0) || down(kb.keys, 0xE4))
			flags |= Common::KBD_CTRL;
		if (down(kb.keys, 0xE2) || down(kb.keys, 0xE6))
			flags |= Common::KBD_ALT;
		for (int u = 0x04; u < 0xE0; u++) {
			const int now_ = down(kb.keys, u), was = down(_keys, u);
			if (now_ == was)
				continue;
			uint16 ascii;
			const Common::KeyCode code = hidToKey(u, ascii, shift);
			if (code != Common::KEYCODE_INVALID)
				pushKey(now_ ? Common::EVENT_KEYDOWN : Common::EVENT_KEYUP, code, ascii, flags);
			if (now_ && _vkbdOpen)
				_vkbdKeyboard = true; // (typing: the pad isn't the letter picker meanwhile)
		}
		memcpy(_keys, kb.keys, sizeof(_keys));
	}
}

/////////////////////////////////////////////////////////////////////////////
// The cart's side
/////////////////////////////////////////////////////////////////////////////

namespace {

#if defined(EMU_SDK_CORE_BUILD)
// (the SDK's tasks: freed by join() once their entry returned)
emu::sdk::task::Task *s_engineTask = nullptr;
emu::sdk::task::Task *s_audioTask = nullptr;
#else
TaskHandle_t s_engineTask = nullptr;
TaskHandle_t s_audioTask = nullptr;
#endif
std::atomic<bool> s_running{false};
std::atomic<bool> s_audioStop{false};
std::atomic<bool> s_audioDone{false};
std::string s_gameDir;
std::string s_status;
// On the ESP32-P4 (the Tab5) the internal heap also hands out the LP SRAM once
// the HP SRAM is fragmented (CONFIG_ESP_SYSTEM_ALLOW_RTC_FAST_MEM_AS_HEAP), and
// code runs several times slower on a stack or buffer there. So there: the
// mixer's stack in PSRAM (cached, as fast as the HP SRAM) and its buffer from
// the HP SRAM only (MALLOC_CAP_DMA: all of it is, the LP SRAM is not).
#if CONFIG_IDF_TARGET_ESP32P4 || (defined(EMU_SDK_CORE_BUILD) && defined(__riscv))
#define SVM_AUDIO_STACK_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define SVM_AUDIO_STACK_KIND emu::sdk::memory::Kind::Psram
#define SVM_FAST_CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT)
#else
#define SVM_AUDIO_STACK_CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
#define SVM_AUDIO_STACK_KIND emu::sdk::memory::Kind::Internal
#define SVM_FAST_CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
#endif

// a state to load when the game starts (save_slot)
std::string s_loadPath;
int s_loadSlot = -1;

void audioTask(void *) {
	const size_t bytes = kMixSamples * 4;
	byte *buf = (byte *)heap_caps_malloc(bytes, SVM_FAST_CAPS);
	if (!buf) {
		buf = (byte *)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
	}
	while (!s_audioStop) {
		Esp32MixerManager *mm = s_system->mixerManager();
		if (s_system->parked || mm->suspended()) {
			vTaskDelay(pdMS_TO_TICKS(10));
			continue;
		}
		mm->mixer()->mixCallback(buf, bytes);
		// paced: waits for room in the board's audio queue
		BoxEmu::get().play_audio(buf, bytes);
	}
	heap_caps_free(buf);
	s_audioDone = true;
#if !defined(EMU_SDK_CORE_BUILD)
	// (tasks made WithCaps are freed by vTaskDeleteWithCaps(), from
	// scummvm_stop(): a self-delete would leave the stack behind)
	vTaskSuspend(nullptr);
#endif
}

// the running engine (for the cleanup after OSystem::quit() jumped out)
struct RunningEngine {
	Engine *engine = nullptr;
	MetaEngine *metaEngine = nullptr;
	DetectedGame game;
	const void *descriptor = nullptr;
	Common::String target;
} s_run;

// a game screen bigger than the board's frame buffer (Myst's 544 x 332, the
// buffer 320 x 240): a snapshot buffer of our own, until the game ends
static uint16_t *s_snapshot = nullptr;
static size_t s_snapshotPixels = 0;

static void freeSnapshot() {
	heap_caps_free(s_snapshot);
	s_snapshot = nullptr;
	s_snapshotPixels = 0;
}

void endEngine() {
	if (s_run.engine) {
		g_system->engineDone();
		s_run.metaEngine->deleteInstance(s_run.engine, s_run.game, s_run.descriptor);
	}
	s_system->setPadJoystick(false);
	s_system->endVirtualKeyboard();
	s_system->dropEvents();
	s_system->renewSaves();
	// (its stack too: Star Trek leaves cursors on it, and its array is in the
	// arena once it has grown)
	Graphics::CursorManager::destroy();
	CursorMan.isVisible();
	g_system->getEventManager()->getKeymapper()->cleanupGameKeymaps();
	s_run.engine = nullptr;
	s_run.metaEngine = nullptr;
	s_run.game = DetectedGame();
	SearchMan.clear();
	if (!s_run.target.empty())
		ConfMan.removeGameDomain(s_run.target);
	s_run.target.clear();
	g_system->getMixer()->stopAll();
	// (the board's other games want the PSRAM)
	s_system->graphics()->release();
	freeSnapshot();
}

// The games whose keymaps take a joystick (the pad is one in them, not the
// pointer): Rebel Assault I and II aim with the stick and fire with A
bool padJoystickGame(const Common::String &gameId) {
	return gameId == "rebel1" || gameId == "rebel2";
}

// Detect the game and make its engine (into s_run). Nothing of this stays on
// the stack while the engine runs: OSystem::quit() jumps over those frames.
Common::Error createEngine() {
	Common::FSNode dir{Common::Path(s_gameDir.c_str(), '/')};
	Common::FSList files;
	if (!dir.getChildren(files, Common::FSNode::kListAll))
		return Common::Error(Common::kPathDoesNotExist, s_gameDir.c_str());
	DetectionResults results = EngineMan.detectGames(files);
	DetectedGames games = results.listRecognizedGames();
	if (games.empty())
		return Common::Error(Common::kNoGameDataFoundError, s_gameDir.c_str());
	const DetectedGame &detected = games[0];
	printf("[scummvm] %s: %s (%s)\n", s_gameDir.c_str(), detected.description.c_str(), detected.gameId.c_str());

	const Common::String target = EngineMan.createTargetForGame(detected);
	s_run.target = target;
	s_system->setPadJoystick(padJoystickGame(detected.gameId));
	ConfMan.setActiveDomain(target);
	ConfMan.set("music_driver", "adlib", target);
	if (s_loadSlot >= 0) {
		// the engine loads the state as it starts (from the cart's slot file)
		ConfMan.setInt("save_slot", s_loadSlot, target);
		s_system->saves()->loadOnce = s_loadPath.c_str();
		s_system->saves()->loadOnceSlot = s_loadSlot;
		s_loadSlot = -1;
	}

	const Plugin *detectionPlugin = EngineMan.findDetectionPlugin(detected.engineId);
	if (!detectionPlugin)
		return Common::kMetaEnginePluginNotFound;
	// the debug channels of this game's engine only, as base/main.cpp's
	// runGame() sets them: detection left the last engine's registered, and
	// an engine that adds its own with the same ids is an error() (Myst's
	// SaveLoad after scumm's)
	DebugMan.addAllDebugChannels(detectionPlugin->get<MetaEngineDetection>().getDebugChannels());
	DetectedGame game;
	const void *descriptor = nullptr;
	Common::Error err = detectionPlugin->get<MetaEngineDetection>().identifyGame(game, &descriptor);
	if (err.getCode() != Common::kNoError)
		return err;
	const Plugin *enginePlugin = PluginMan.findEnginePlugin(detected.engineId);
	if (!enginePlugin)
		return Common::kEnginePluginNotFound;
	MetaEngine &metaEngine = enginePlugin->get<MetaEngine>();
	metaEngine.registerDefaultSettings(target);
	Engine *engine = nullptr;
	err = metaEngine.createInstance(g_system, &engine, game, descriptor);
	if (err.getCode() != Common::kNoError || !engine) {
		metaEngine.deleteInstance(engine, game, descriptor);
		return err.getCode() != Common::kNoError ? err : Common::Error(Common::kUnknownError);
	}
	engine->setMetaEngine(&metaEngine);
	engine->initializePath(dir);
	// the game's keymaps, as base/main.cpp's runGame() adds them (made
	// before the game's arena begins, on the heap: endEngine() drops them)
	Common::Keymapper *keymapper = g_system->getEventManager()->getKeymapper();
	for (Common::Keymap *keymap : metaEngine.initKeymaps(target.c_str()))
		keymapper->addGameKeymap(keymap);
	s_run.engine = engine;
	s_run.metaEngine = &metaEngine;
	s_run.game = game;
	s_run.descriptor = descriptor;
	return Common::kNoError;
}

// The game's arena (esp32-alloc.cpp): what the game allocates while it
// runs, given back whole when it ends
uint8_t *s_arenaBlock = nullptr;
// (a block of the board's for it, scummvm_set_arena(): used instead)
uint8_t *s_givenArena = nullptr;
size_t s_givenArenaSize = 0;
constexpr size_t kArenaMax = 6 * 1024 * 1024;
constexpr size_t kArenaMin = 1024 * 1024;
constexpr size_t kArenaMargin = 1024 * 1024; // for the rest of the board meanwhile

void beginArena() {
	if (s_givenArena) {
		s_arenaBlock = s_givenArena;
		// (all of it: the board sized it for the games, scummvm.core's 8 MB)
		if (!scummvm_arena_begin(s_arenaBlock, s_givenArenaSize)) {
			printf("[scummvm] no arena in the board's block: the game uses the heap\n");
			s_arenaBlock = nullptr;
		}
		return;
	}
	const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
	const size_t size = largest > kArenaMargin + kArenaMin ? MIN(kArenaMax, largest - kArenaMargin) : 0;
	if (size)
		s_arenaBlock = (uint8_t *)heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
	if (!s_arenaBlock || !scummvm_arena_begin(s_arenaBlock, size)) {
		printf("[scummvm] no arena (largest PSRAM block %u B): the game uses the heap\n", (unsigned)largest);
		heap_caps_free(s_arenaBlock);
		s_arenaBlock = nullptr;
	}
}

void endArena() {
	if (!s_arenaBlock)
		return;
	// (what's left are the locals of the frames OSystem::quit() jumped over)
	scummvm_arena_end();
	if (s_arenaBlock != s_givenArena)
		heap_caps_free(s_arenaBlock);
	s_arenaBlock = nullptr;
}

Common::Error runEngine() {
	const Common::Error err = createEngine();
	if (err.getCode() != Common::kNoError)
		return err;
	beginArena();
	g_system->engineInit();
	g_system->getEventManager()->purgeKeyboardEvents();
	g_system->getEventManager()->purgeMouseEvents();
	return s_run.engine->run();
}

void engineTask(void *) {
	Common::Error err = Common::kNoError;
	s_quitJumpTask = xTaskGetCurrentTaskHandle();
	if (setjmp(s_quitJump) == 0)
		err = runEngine();
	s_quitJumpTask = nullptr;
	// the clean-up's own allocations (if any) must outlive the arena
	scummvm_arena_stop();
	endEngine();
	endArena();
	scummvm_alloc_report("/sdcard/saves/scummvm_leaks.txt");
	s_status = err.getCode() == Common::kNoError ? "" : err.getDesc().c_str();
	printf("[scummvm] engine done: %s\n", s_status.empty() ? "ok" : s_status.c_str());
	s_running = false;
#if !defined(EMU_SDK_CORE_BUILD)
	vTaskSuspend(nullptr); // deleted by scummvm_stop()
#endif
}

} // namespace

void scummvm_prepare() {
	if (s_system)
		return;
	{
		s_system = new OSystem_Esp32();
		g_system = s_system;
		s_system->initBackend();
		// the keymapper's inputs (base/main.cpp's setupKeymapper(), which
		// this build doesn't run), before anything adds a keymap: a game's
		// keymaps turn them into its actions (Myst's clicks are one)
		s_system->getEventManager()->getKeymapper()->registerHardwareInputSet(s_system->getHardwareInputSet(), nullptr);
		PluginManager::instance().init();
		PluginManager::instance().loadAllPlugins();
		PluginManager::instance().loadDetectionPlugin();
		ConfMan.loadDefaultConfigFile(Common::Path());
		// (base/commandLine.cpp's registerDefaults(), which this build
		// doesn't have: the ones engines read. Without them a volume reads
		// as 0 when an engine syncs its sound settings -- silent speech.)
		ConfMan.registerDefault("music_volume", 192);
		ConfMan.registerDefault("sfx_volume", 192);
		ConfMan.registerDefault("speech_volume", 192);
		ConfMan.registerDefault("music_mute", false);
		ConfMan.registerDefault("sfx_mute", false);
		ConfMan.registerDefault("speech_mute", false);
		ConfMan.registerDefault("mute", false);
		ConfMan.registerDefault("music_driver", "auto");
		ConfMan.registerDefault("language", "en");
		ConfMan.registerDefault("subtitles", true);
		ConfMan.registerDefault("talkspeed", 60);
		ConfMan.registerDefault("confirm_exit", false);
		// (scumm registers these as a v7 game runs, in the game's arena; made
		// here, they are on the heap, and still good after it)
		ConfMan.registerDefault("dimuse_sample_rate", 22050);
		ConfMan.registerDefault("dimuse_low_latency_mode", false);
		// singletons a game would otherwise make in its arena (which goes
		// when the game ends): made now, in the heap
		GUI::GuiManager::instance();
		FontMan.getFontByUsage(Graphics::FontManager::kGUIFont);
		MusicMan.getPlugins();
		CursorMan.isVisible();
		// and the ones a game's set-up makes (outside the arena: ~10 KB in
		// the middle of the heap otherwise, splitting its biggest block)
		SearchMan.clear();
		EngineMan.getPlugins(PLUGIN_TYPE_ENGINE);
		DebugMan.getDebugChannels();
		ConfMan.set("savepath", "/sdcard/saves", Common::ConfigManager::kApplicationDomain);
	}
}

static bool start(const std::string &game_dir, bool paused) {
	if (s_running)
		return false;
	scummvm_prepare();
	s_gameDir = game_dir;
	s_status.clear();
	scummvm_alloc_new_generation();
	s_system->_quit = false;
	s_system->quitRequested = false;
	s_system->pauseRequested = paused;
	s_system->request = OSystem_Esp32::Request::NONE;
	s_system->_saveAsked = false;
	s_system->saves()->endRedirect();
	s_system->getMixer()->stopAll();
	auto &emu = BoxEmu::get();
	emu.audio_sample_rate(kSampleRate);
	emu.audio_max_wait_ms(30);
	s_audioStop = false;
	s_audioDone = false;
	s_running = true;
#if defined(EMU_SDK_CORE_BUILD)
	// (the SDK's priorities are relative to the caller's: the same ones)
	const int32_t self = (int32_t)uxTaskPriorityGet(nullptr);
	s_audioTask = emu::sdk::task::start("svm_audio", audioTask, nullptr, 6 * 1024, 15 - self, 1, SVM_AUDIO_STACK_KIND);
	// engines recurse deeply: a big stack, in PSRAM
	s_engineTask = emu::sdk::task::start("scummvm", engineTask, nullptr, 96 * 1024, 5 - self, 1,
	                                     emu::sdk::memory::Kind::Psram);
	if (!s_engineTask) {
		s_running = false;
		return false;
	}
#else
	xTaskCreatePinnedToCoreWithCaps(audioTask, "svm_audio", 6 * 1024, nullptr, 15, &s_audioTask, 1,
	                                SVM_AUDIO_STACK_CAPS);
	// engines recurse deeply: a big stack, in PSRAM
	if (xTaskCreatePinnedToCoreWithCaps(engineTask, "scummvm", 96 * 1024, nullptr, 5, &s_engineTask, 1,
	                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
		s_running = false;
		return false;
	}
#endif
	return true;
}

bool scummvm_start(const std::string &game_dir) { return start(game_dir, false); }

void scummvm_set_arena(void *block, size_t size) {
	s_givenArena = size >= kArenaMin ? (uint8_t *)block : nullptr;
	s_givenArenaSize = s_givenArena ? size : 0;
}

bool scummvm_running() { return s_running; }

std::string scummvm_status() { return s_status; }

void scummvm_pause() {
	if (!s_running || !s_system)
		return;
	s_system->pauseRequested = true;
	for (int i = 0; i < 500 && s_running && !s_system->parked; i++)
		vTaskDelay(pdMS_TO_TICKS(10));
	// (tracking builds: what the game holds now)
	scummvm_alloc_report("/sdcard/saves/scummvm_live.txt");
}

void scummvm_resume() {
	if (!s_system)
		return;
	s_system->pauseRequested = false;
}

// (paths come as plain strings: a std::string made while a game runs is in its
// arena, and a load outlives that)
static bool copyPath(char (&to)[256], const char *path) {
	if (!path || !*path || strlen(path) >= sizeof(to))
		return false;
	Common::strlcpy(to, path, sizeof(to));
	return true;
}

static bool request(OSystem_Esp32::Request r, const char *path, int slot) {
	if (!s_running || !s_system || !s_system->parked || !copyPath(s_system->requestPath, path))
		return false;
	s_system->requestSlot = slot;
	s_system->_requestSinceMs = s_system->getMillis();
	xSemaphoreTake(s_system->requestDone, 0);
	s_system->request = r;
	// (20 s at most, or until the game ends by itself)
	for (int i = 0; i < 200 && s_running; i++)
		if (xSemaphoreTake(s_system->requestDone, pdMS_TO_TICKS(100)) == pdTRUE)
			return s_system->requestOk;
	s_system->request = OSystem_Esp32::Request::NONE;
	return xSemaphoreTake(s_system->requestDone, 0) == pdTRUE && s_system->requestOk;
}

bool scummvm_save(const char *path, int slot) { return request(OSystem_Esp32::Request::SAVE, path, slot); }

// Engines load a state best as they start (ScummVM's save_slot): the game
// is restarted with it, parked like the one it replaces (the pause menu is up)
bool scummvm_load(const char *path, int slot) {
	char file[256], dir[256];
	if (!s_running || !s_system || !copyPath(file, path) || !copyPath(dir, s_gameDir.c_str()) ||
	    !Common::FSNode(Common::Path(file, '/')).exists())
		return false;
	scummvm_stop();
	s_loadPath = file;
	s_loadSlot = slot;
	return start(dir, true);
}

void scummvm_stop() {
	if (s_running) {
		s_system->quitRequested = true;
		scummvm_resume();
		// (the board's buffers go when the cart does: the engine must be gone)
		for (int i = 0; s_running; i++) {
			if (i == 500)
				printf("[scummvm] still waiting for the engine to quit\n");
			vTaskDelay(pdMS_TO_TICKS(10));
		}
	}
	// the engine task has suspended itself (or never started)
	if (s_engineTask) {
#if defined(EMU_SDK_CORE_BUILD)
		emu::sdk::task::join(s_engineTask); // (its entry returned)
#else
		while (eTaskGetState(s_engineTask) != eSuspended)
			vTaskDelay(pdMS_TO_TICKS(1));
		vTaskDeleteWithCaps(s_engineTask);
#endif
		s_engineTask = nullptr;
	}
	if (s_audioTask) {
		s_audioStop = true;
#if defined(EMU_SDK_CORE_BUILD)
		emu::sdk::task::join(s_audioTask);
#else
		while (!s_audioDone || eTaskGetState(s_audioTask) != eSuspended)
			vTaskDelay(pdMS_TO_TICKS(1));
		vTaskDeleteWithCaps(s_audioTask);
#endif
		s_audioTask = nullptr;
	}
	BoxEmu::get().audio_sample_rate(48000);
}

void scummvm_shutdown() {
	scummvm_stop();
	if (!s_system)
		return;
	// (base/main.cpp's, at ScummVM's end; and the detection's cache of the
	// games' files, which it keeps)
	AdvancedDetectorCacheManager::destroy();
	PluginManager::destroy();
	GUI::GuiManager::destroy();
	Common::ConfigManager::destroy();
	Common::DebugManager::destroy();
	Common::OSDMessageQueue::destroy();
	Common::SearchManager::destroy();
	MusicManager::destroy();
	Graphics::CursorManager::destroy();
	Graphics::FontManager::destroy();
	EngineManager::destroy();
	Graphics::YUVToRGBManager::destroy();
	s_system->destroy();
	s_system = nullptr;
	g_system = nullptr;
}

std::pair<int, int> scummvm_video_size() {
	if (!s_system)
		return {320, 200};
	return {s_system->graphics()->getWidth(), s_system->graphics()->getHeight()};
}

std::span<uint8_t> scummvm_video_buffer() {
	if (!s_system)
		return {};
	int w = 0, h = 0;
	uint16_t *dst = (uint16_t *)BoxEmu::get().frame_buffer1();
	size_t room = BoxEmu::FRAME_BUFFER_PIXELS;
	const size_t pixels = (size_t)s_system->graphics()->getWidth() * s_system->graphics()->getHeight();
	if (pixels > room) {
		if (s_snapshotPixels < pixels) {
			freeSnapshot();
			s_snapshot = (uint16_t *)heap_caps_malloc(pixels * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
			s_snapshotPixels = s_snapshot ? pixels : 0;
		}
		if (s_snapshot) {
			dst = s_snapshot;
			room = s_snapshotPixels;
		}
	}
	const size_t n = s_system->graphics()->snapshotRgb565(dst, room, w, h);
	return std::span<uint8_t>((uint8_t *)dst, n * 2);
}
