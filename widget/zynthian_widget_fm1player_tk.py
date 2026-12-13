#!/usr/bin/python3
# -*- coding: utf-8 -*-
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 Ronald Summers and contributors
# ******************************************************************************
# ZYNTHIAN PROJECT: Zynthian GUI
#
# Zynthian Widget Class for FM1Player (the LV2 instrument that plays FM-1 firmware cores)
#
# Shows the running firmware's own 240 x 240 screen, whichever core the Firmware port has loaded. The
# plugin (fm1player.so) runs the core and publishes each
# frame to shared memory, /dev/shm/fm1player_<pid of the plugin's jalv process>; this widget maps that
# file and paints it on a canvas.
#
# Installed in the plugin bundle (fm1player.lv2) with its help page (zynthian_widget_fm1player.html), and
# declared in the bundle's manifest.ttl as a zyngui:widget UI of the plugin.
# ******************************************************************************

import mmap
import os
import struct
import time
import logging
import tkinter

from PIL import Image, ImageTk

from zyngui import zynthian_gui_config
from zyngui import zynthian_widget_base

# One widget per chain: each chain's plugin runs in its own jalv process, with its own screen
MULTI_INSTANCE = True

SHM_MAGIC = 0x31504D46      # "FMP1", little endian
SHM_HEADER = 32             # u32 magic, u32 version, u32 seq, u16 w, u16 h, u32 format (1 = RGB888)
SHM_PATH = "/dev/shm/fm1player_{}"
READER_OFF = 24             # header word 6: bumped while the screen is shown (the plugin converts it only then)


class FM1PlayerFrameReader:
    """ Reads the plugin's published frames. No Tk here, so it can be tested on its own. """

    def __init__(self):
        self.path = None
        self.fd = None
        self.mm = None
        self.last_seq = -1
        self.width = 240
        self.height = 240
        self.writable = False
        self.t_touch = 0.0
        self.touches = 0

    def close(self):
        try:
            if self.mm is not None:
                self.mm.close()
        except Exception:
            pass
        try:
            if self.fd is not None:
                os.close(self.fd)
        except Exception:
            pass
        self.mm = None
        self.fd = None
        self.writable = False
        self.last_seq = -1

    def open(self, path):
        """ Map the frame file. Returns True when it is mapped. """
        self.close()
        self.path = path
        try:
            try:    # (read-write for the reader word only; another user's file: read-only, 1 frame a second)
                self.fd, self.writable = os.open(path, os.O_RDWR), True
            except OSError:
                self.fd, self.writable = os.open(path, os.O_RDONLY), False
            size = os.fstat(self.fd).st_size
            if size < SHM_HEADER:
                raise ValueError("short file")
            self.mm = mmap.mmap(self.fd, size, access=mmap.ACCESS_READ)
            return True
        except Exception:
            self.close()
            return False

    def touch(self):
        """ Tell the plugin the screen is shown (the header's reader word, every 0.25 s) """
        now = time.monotonic()
        if self.writable and now - self.t_touch >= 0.25:
            self.t_touch = now
            self.touches = (self.touches + 1) & 0xFFFFFFFF or 1
            try:
                os.pwrite(self.fd, struct.pack("<I", self.touches), READER_OFF)
            except OSError:
                self.writable = False

    def read(self):
        """ The newest frame as RGB bytes, or None when there is nothing new (or a write is in progress). """
        mm = self.mm
        if mm is None:
            return None
        try:
            magic, version, seq, w, h, fmt = struct.unpack_from("<IIIHHI", mm, 0)
            if magic != SHM_MAGIC or version != 1 or fmt != 1 or seq & 1 or seq == self.last_seq:
                return None
            if w < 1 or h < 1 or SHM_HEADER + w * h * 3 > len(mm):
                return None
            data = mm[SHM_HEADER:SHM_HEADER + w * h * 3]
            if struct.unpack_from("<I", mm, 8)[0] != seq:
                return None         # the plugin wrote while we copied: take the next one
            self.last_seq = seq
            self.width = w
            self.height = h
            return data
        except Exception:
            return None


def _resample(name):
    try:
        return getattr(Image.Resampling, name)
    except AttributeError:
        return getattr(Image, name)


class zynthian_widget_fm1player_tk(zynthian_widget_base.zynthian_widget_base):

    def __init__(self, parent):
        super().__init__(parent)

        self.reader = FM1PlayerFrameReader()
        self.photo = None
        self.photo_side = 0
        self.side = 1
        self.attach_pid = None
        self.attach_try = 0.0

        self.widget_canvas = tkinter.Canvas(self,
                                            bd=0,
                                            highlightthickness=0,
                                            relief='flat',
                                            bg="#000000")
        self.widget_canvas.grid(sticky='news')

        self.image_item = self.widget_canvas.create_image(0, 0, anchor=tkinter.CENTER)
        self.text_item = self.widget_canvas.create_text(
            0, 0,
            text="FM1Player",
            fill=zynthian_gui_config.color_tx_off,
            font=(zynthian_gui_config.font_family, 16))

    def on_size(self, event):
        if not super().on_size(event):
            return
        self.side = max(1, min(self.width, self.height))
        self.widget_canvas.coords(self.image_item, self.width // 2, self.height // 2)
        self.widget_canvas.coords(self.text_item, self.width // 2, self.height // 2)
        self.widget_canvas.itemconfigure(self.text_item,
                                         font=(zynthian_gui_config.font_family, max(8, int(0.06 * self.height))))
        self.photo = None       # the picture is made again at the new size
        self.reader.last_seq = -1

    def set_processor(self, processor):
        super().set_processor(processor)
        self.attach()

    def get_monitors(self):
        # The frames come from shared memory, not from the plugin's monitor ports:
        # skip the jalv round trip the base class makes on each update
        pass

    def plugin_pid(self):
        try:
            return self.processor.engine.proc.pid
        except Exception:
            return None

    def attach(self):
        pid = self.plugin_pid()
        self.attach_pid = pid
        self.attach_try = time.monotonic()
        if pid is None:
            self.reader.close()
            return False
        return self.reader.open(SHM_PATH.format(pid))

    def refresh_gui(self):
        if self.reader.mm is None or self.plugin_pid() != self.attach_pid:
            # not mapped yet (the plugin is starting) or the engine was restarted: look again, once a second
            if time.monotonic() - self.attach_try < 1.0 or not self.attach():
                return
        self.reader.touch()
        data = self.reader.read()
        if data is None:
            return
        try:
            img = Image.frombuffer("RGB", (self.reader.width, self.reader.height), data, "raw", "RGB", 0, 1)
            if self.side != self.reader.width:
                method = "NEAREST" if self.side % self.reader.width == 0 else "BILINEAR"
                img = img.resize((self.side, self.side), _resample(method))
            if self.photo is None or self.photo_side != img.width:
                self.photo = ImageTk.PhotoImage(img)
                self.photo_side = img.width
                self.widget_canvas.itemconfig(self.image_item, image=self.photo)
            else:
                self.photo.paste(img)
            self.widget_canvas.itemconfig(self.text_item, state=tkinter.HIDDEN)
        except Exception as e:
            logging.error(f"FM1Player widget: can't draw the frame => {e}")

# ------------------------------------------------------------------------------
