#pragma once

#include "Emu/Io/usb_device.h"

#include <rtmidi_c.h>

class usb_device_rb3_midi_guitar : public usb_device_emulated
{
#ifdef RPCS3_PLATFORM_PS5
public:
	// PS5SX3 TB23 (AI-assisted): the adapter fed with a Wii Pro Guitar receiver's own reports (ps5/input/ps5_usb_proguitar.h), no MIDI port
	struct ps5_receiver
	{
		u32 channel = 0; // the USB pad reader's slot that has the receiver
		u32 owner = 0;   // the receiver's number in that slot
	};
#endif

private:
	usz response_pos = 0;
	bool buttons_enabled = false;
	RtMidiInPtr midi_in{};

	// button states
	struct
	{
		u8 count = 0;

		bool cross = false;
		bool circle = false;
		bool square = false;
		bool triangle = false;

		bool start = false;
		bool select = false;
		bool tilt_sensor = false;
		bool sustain_pedal = false; // used for overdrive

		u8 dpad = 8;

		std::array<u8, 6> frets{};
		std::array<u8, 6> string_velocities{};
	} button_state;

	void add_descriptors(bool twentytwo_fret);
	void parse_midi_message(u8* msg, usz size);
	void write_state(u8* buf);

#ifdef RPCS3_PLATFORM_PS5
	bool ps5_raw = false;
	ps5_receiver ps5_input{};
	u64 ps5_first_read = 0;
	u64 ps5_last_log = 0;
	u64 ps5_refused = 0;

	void ps5_interrupt_transfer(u32 buf_size, u8* buf, u32 endpoint, UsbTransfer* transfer);
#endif

public:
	usb_device_rb3_midi_guitar(const std::array<u8, 7>& location, std::string_view device_name, bool twentytwo_fret);
#ifdef RPCS3_PLATFORM_PS5
	// The 17-fret adapter (the Fender Mustang's), its interrupt IN reports from the receiver.
	usb_device_rb3_midi_guitar(const std::array<u8, 7>& location, ps5_receiver receiver);
#endif
	~usb_device_rb3_midi_guitar();

	void control_transfer(u8 bmRequestType, u8 bRequest, u16 wValue, u16 wIndex, u16 wLength, u32 buf_size, u8* buf, UsbTransfer* transfer) override;
	void interrupt_transfer(u32 buf_size, u8* buf, u32 endpoint, UsbTransfer* transfer) override;
};
