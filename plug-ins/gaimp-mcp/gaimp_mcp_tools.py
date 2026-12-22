#   GAIMP - AI-native image editor
#   Copyright (C) 2026 The GAIMP authors
#
#   This program is free software: you can redistribute it and/or modify
#   it under the terms of the GNU General Public License as published by
#   the Free Software Foundation; either version 3 of the License, or
#   (at your option) any later version.
#
#   This program is distributed in the hope that it will be useful,
#   but WITHOUT ANY WARRANTY; without even the implied warranty of
#   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
#   GNU General Public License for more details.
#
#   You should have received a copy of the GNU General Public License
#   along with this program.  If not, see <https://www.gnu.org/licenses/>.

"""Tool half of the gaimp-mcp bridge: MCP tools implemented on libgimp.

Threading rule: functions in this module that touch Gimp/Gegl objects
must only run on the plug-in's main thread.  Backend.call_tool() is
called from HTTP worker threads; it does the permission checks (pure
Python) and then hands the actual work to MainThreadRunner, which queues
it on the GLib main loop and waits for the result with a timeout.
"""

import base64
import contextlib
import io
import json
import os
import re
import sys
import threading
import time
import traceback
import urllib.parse

import gi
gi.require_version('Gimp', '3.0')
from gi.repository import Gimp
gi.require_version('Gegl', '0.4')
from gi.repository import Gegl
from gi.repository import GObject
from gi.repository import GLib
from gi.repository import Gio

import gaimp_mcp_png
from gaimp_mcp_server import ToolError, RpcError, INVALID_PARAMS, PERMISSION_LEVELS

TEMP_PROC_PREFIX = 'gaimp-mcp-'
LEVEL_RANK = {name: i for i, name in enumerate(PERMISSION_LEVELS)}
THUMBNAIL_MAX = 1024  # gimp_image_get_thumbnail_data() caps at 1024


# ---------------------------------------------------------------------------
# Main-thread marshalling


class MainThreadRunner:
    """Run callables on the GLib main loop and wait for their result."""

    def __init__(self):
        self._lock = threading.Lock()
        # Event of a call that timed out while already running on the main
        # thread; until it finishes, new calls are refused as "busy" instead
        # of silently piling up behind it.
        self._stuck = None

    def busy(self):
        with self._lock:
            if self._stuck is not None and self._stuck.is_set():
                self._stuck = None
            return self._stuck is not None

    def run(self, fn, timeout):
        if self.busy():
            raise ToolError('busy: an earlier call timed out and is still running in GAIMP; '
                            'retry in a moment')
        done = threading.Event()
        box = {'state': 'queued'}
        lock = threading.Lock()

        def job():
            with lock:
                if box['state'] == 'abandoned':
                    return GLib.SOURCE_REMOVE
                box['state'] = 'running'
            try:
                box['result'] = fn()
            except BaseException as e:  # noqa: B902 - re-raised on caller thread
                box['error'] = e
                box['tb'] = traceback.format_exc()
            finally:
                done.set()
            return GLib.SOURCE_REMOVE

        GLib.idle_add(job)
        if not done.wait(timeout):
            with lock:
                started = box['state'] == 'running'
                if not started:
                    box['state'] = 'abandoned'
            if started:
                with self._lock:
                    self._stuck = done
                raise ToolError('timed out after %ss; the operation is still running in GAIMP '
                                'and its result will be discarded (check image_info before '
                                'retrying)' % timeout)
            raise ToolError('timed out after %ss waiting for GAIMP to become idle '
                            '(a modal dialog or a long operation may be blocking it); '
                            'nothing was changed' % timeout)
        if 'error' in box:
            raise box['error']
        return box['result']


# ---------------------------------------------------------------------------
# Small helpers


def _enum_member(enum_cls, value, what):
    if isinstance(value, bool):
        raise ToolError('%s: expected a name or integer, got a boolean' % what)
    if isinstance(value, int):
        try:
            return enum_cls(value)
        except (ValueError, TypeError):
            raise ToolError('%s: %d is not a valid value' % (what, value))
    if isinstance(value, str):
        key = value.strip().upper().replace('-', '_').replace(' ', '_')
        member = getattr(enum_cls, key, None)
        if member is not None and isinstance(member, enum_cls):
            return member
        for member in _enum_values(enum_cls):
            if getattr(member, 'value_nick', None) == value or getattr(member, 'value_name', None) == value:
                return member
    raise ToolError('%s: unknown value %r; valid: %s'
                    % (what, value, ', '.join(_enum_nicks(enum_cls))))


def _enum_values(enum_cls):
    values = getattr(enum_cls, '__enum_values__', None)
    if values:
        return list(values.values())
    return [m for m in vars(enum_cls).values() if isinstance(m, enum_cls)]


def _enum_nicks(enum_cls):
    out = []
    for m in _enum_values(enum_cls):
        nick = getattr(m, 'value_nick', None) or str(m)
        if nick not in out:
            out.append(nick)
    return out


def _enum_out(member):
    return getattr(member, 'value_nick', None) or str(member)


# Colour convention: every colour an agent passes or gets back is
# sRGB-encoded (non-linear, like CSS and every colour picker), so "#ff6600"
# and {r: 1, g: 0.4, b: 0} both mean the orange a user expects.  Never use
# Gegl.Color.set_rgba()/get_rgba() here: they work in *linear* light, which
# turned "#ff6600" into about "#ffaa00".  The *_with_space() variants with
# no space use the sRGB-encoded "R'G'B'A double" format.

def _set_srgb(color, r, g, b, a):
    color.set_rgba_with_space(r, g, b, a, None)
    return color


def _get_srgb(color):
    return color.get_rgba_with_space(None)


def parse_color(value):
    """'#rrggbb[aa]', CSS colour names/functions, or {r,g,b,a} in 0..1 or
    0..255, all sRGB-encoded."""
    color = Gegl.Color.new('black')
    if isinstance(value, str):
        text = value.strip()
        if re.fullmatch(r'#?[0-9a-fA-F]{6}([0-9a-fA-F]{2})?', text):
            h = text.lstrip('#')
            r, g, b = (int(h[i:i + 2], 16) / 255.0 for i in (0, 2, 4))
            a = int(h[6:8], 16) / 255.0 if len(h) == 8 else 1.0
            return _set_srgb(color, r, g, b, a)
        # Defer to GAIMP's CSS colour parser for names, rgb(), hsl() ...
        parsed = Gimp.color_parse_css(text) if hasattr(Gimp, 'color_parse_css') else None
        if parsed is None:
            raise ToolError('cannot parse colour %r (use "#rrggbb", a CSS name or {r,g,b,a})' % value)
        return parsed
    if isinstance(value, dict):
        try:
            comps = [float(value.get(k, 1.0 if k == 'a' else 0.0)) for k in ('r', 'g', 'b', 'a')]
        except (TypeError, ValueError):
            raise ToolError('colour components must be numbers')
        if any(c > 1.0 for c in comps[:3]) or comps[3] > 1.0:
            comps = [c / 255.0 for c in comps[:3]] + [comps[3] / 255.0 if comps[3] > 1.0 else comps[3]]
        return _set_srgb(color, *comps)
    raise ToolError('colour must be a string or an {r,g,b,a} object')


def color_out(color):
    r, g, b, a = _get_srgb(color)
    clamp = lambda v: max(0, min(255, int(round(v * 255))))
    return {'hex': '#%02x%02x%02x%02x' % (clamp(r), clamp(g), clamp(b), clamp(a)),
            'r': round(r, 6), 'g': round(g, 6), 'b': round(b, 6), 'a': round(a, 6)}


def _file_path(gfile):
    if gfile is None:
        return None
    return gfile.get_path() or gfile.get_uri()


def _require(args, key, kind, what=None):
    if key not in args:
        raise ToolError('missing required argument "%s"' % key)
    return _check_type(args[key], kind, what or key)


def _opt(args, key, kind, default=None):
    if key not in args or args[key] is None:
        return default
    return _check_type(args[key], kind, key)


def _check_type(value, kind, what):
    if kind is int:
        if isinstance(value, bool) or not isinstance(value, int):
            if isinstance(value, float) and value.is_integer():
                return int(value)
            raise ToolError('"%s" must be an integer' % what)
    elif kind is float:
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            raise ToolError('"%s" must be a number' % what)
        return float(value)
    elif kind is bool:
        if not isinstance(value, bool):
            raise ToolError('"%s" must be true or false' % what)
    elif kind is str:
        if not isinstance(value, str):
            raise ToolError('"%s" must be a string' % what)
    elif kind is dict:
        if not isinstance(value, dict):
            raise ToolError('"%s" must be an object' % what)
    elif kind is list:
        if not isinstance(value, list):
            raise ToolError('"%s" must be an array' % what)
    return value


def get_image(image_id):
    if image_id is None:
        images = Gimp.get_images()
        if len(images) == 1:
            return images[0]
        raise ToolError('"image_id" is required (%d images are open; see list_images)' % len(images))
    image = Gimp.Image.get_by_id(image_id)
    if image is None or not image.is_valid():
        raise ToolError('no image with id %s (see list_images)' % image_id)
    return image


def get_item(item_id, kind=Gimp.Item, what='item'):
    item = Gimp.Item.get_by_id(item_id)
    if item is None or not item.is_valid():
        raise ToolError('no %s with id %s (see image_info)' % (what, item_id))
    if not isinstance(item, kind):
        raise ToolError('item %s is a %s, not a %s' % (item_id, type(item).__name__, what))
    return item


def default_drawable(image):
    drawables = image.get_selected_drawables()
    if len(drawables) == 1:
        return drawables[0]
    layers = image.get_layers()
    if drawables:
        raise ToolError('several drawables are selected; pass "drawable_id"')
    if layers:
        return layers[0]
    raise ToolError('the image has no layers; add one first')


def item_info(item):
    info = {'id': item.get_id(), 'name': item.get_name(), 'type': type(item).__name__.lower(),
            'visible': item.get_visible()}
    if isinstance(item, Gimp.Drawable):
        ok, ox, oy = item.get_offsets()
        info.update({'width': item.get_width(), 'height': item.get_height(),
                     'offset_x': ox, 'offset_y': oy, 'has_alpha': item.has_alpha()})
    if isinstance(item, Gimp.Layer):
        info['opacity'] = round(item.get_opacity(), 3)
        info['mode'] = _enum_out(item.get_mode())
        info['text_layer'] = item.is_text_layer()
        filters = item.get_filters() or []
        if filters:
            info['filters'] = [{'id': f.get_id(), 'operation': f.get_operation_name(),
                                'name': f.get_name(), 'visible': f.get_visible(),
                                'opacity': round(f.get_opacity(), 3)} for f in filters]
        if item.get_mask() is not None:
            info['mask_id'] = item.get_mask().get_id()
    if item.is_group():
        info['children'] = [item_info(c) for c in item.get_children()]
    return info


def image_summary(image):
    return {'id': image.get_id(), 'name': image.get_name(),
            'width': image.get_width(), 'height': image.get_height(),
            'file': _file_path(image.get_file()), 'dirty': image.is_dirty()}


def image_full_info(image):
    info = image_summary(image)
    ok, xres, yres = image.get_resolution()
    ok, non_empty, x1, y1, x2, y2 = Gimp.Selection.bounds(image)
    info.update({
        'base_type': _enum_out(image.get_base_type()),
        'precision': _enum_out(image.get_precision()),
        'resolution': [round(xres, 3), round(yres, 3)],
        'imported_file': _file_path(image.get_imported_file()),
        'exported_file': _file_path(image.get_exported_file()),
        'undo_enabled': image.undo_is_enabled(),
        'selection': ({'x': x1, 'y': y1, 'width': x2 - x1, 'height': y2 - y1}
                      if non_empty else None),
        'selected_drawables': [d.get_id() for d in image.get_selected_drawables()],
        'layers': [item_info(layer) for layer in image.get_layers()],
        'channels': [item_info(c) for c in image.get_channels()],
        'paths': [{'id': p.get_id(), 'name': p.get_name()} for p in image.get_paths()],
    })
    return info


def image_dirs(image, include_exported=True):
    getters = ['get_file', 'get_xcf_file', 'get_imported_file']
    if include_exported:
        getters.append('get_exported_file')
    dirs = set()
    for getter in getters:
        f = getattr(image, getter)()
        path = f.get_path() if f is not None else None
        if path:
            dirs.add(os.path.realpath(os.path.dirname(path)))
    return dirs


def render_png(image, drawable, max_size):
    """PNG bytes of the image projection (or one drawable) without touching undo."""
    target = drawable if drawable is not None else image
    width, height = target.get_width(), target.get_height()
    max_size = max(1, min(int(max_size), THUMBNAIL_MAX))
    scale = min(1.0, float(max_size) / max(width, height))
    w = max(1, int(round(width * scale)))
    h = max(1, int(round(height * scale)))
    res = target.get_thumbnail_data(w, h)
    data, tw, th, bpp = res
    if data is None:
        raise ToolError('GAIMP returned no preview data')
    pixels = data.get_data() if hasattr(data, 'get_data') else bytes(data)
    return gaimp_mcp_png.encode(tw, th, bpp, pixels), tw, th


# ---------------------------------------------------------------------------
# JSON <-> GValue conversion for pdb_call

_INT_TYPES = {'gint', 'guint', 'glong', 'gulong', 'gint64', 'guint64', 'gchar', 'guchar'}


def _pytype(spec):
    try:
        return spec.value_type.pytype
    except AttributeError:
        return None


def _enum_class(spec):
    # spec.default_value is a plain int for enum specs; the Python enum class
    # comes from the value GType.
    pt = _pytype(spec)
    if isinstance(pt, type) and issubclass(pt, GObject.GEnum):
        return pt
    # The wrapper class is created lazily: until something touches e.g.
    # Gimp.ConvertDitherType, the GType has no Python type yet.
    gname = spec.value_type.name
    for prefix, module in (('Gimp', Gimp), ('Gegl', Gegl)):
        if gname.startswith(prefix):
            cls = getattr(module, gname[len(prefix):], None)
            if isinstance(cls, type) and issubclass(cls, GObject.GEnum):
                return cls
    return type(spec.default_value)


def spec_description(spec):
    """JSON description of a GParamSpec for pdb_describe."""
    vt = spec.value_type
    d = {'name': spec.name, 'type': vt.name, 'blurb': spec.get_blurb() or ''}
    fund = GObject.type_fundamental(vt)
    try:
        if fund in (GObject.TYPE_INT, GObject.TYPE_UINT, GObject.TYPE_INT64, GObject.TYPE_UINT64,
                    GObject.TYPE_LONG, GObject.TYPE_ULONG, GObject.TYPE_DOUBLE, GObject.TYPE_FLOAT,
                    GObject.TYPE_CHAR, GObject.TYPE_UCHAR):
            d['minimum'] = spec.minimum
            d['maximum'] = spec.maximum
            d['default'] = spec.default_value
        elif fund in (GObject.TYPE_BOOLEAN, GObject.TYPE_STRING):
            d['default'] = spec.default_value
        elif fund == GObject.TYPE_ENUM:
            enum_cls = _enum_class(spec)
            d['default'] = _enum_out(enum_cls(spec.default_value))
            d['values'] = _enum_nicks(enum_cls)
        elif fund == GObject.TYPE_FLAGS:
            d['default'] = int(spec.default_value)
    except (AttributeError, TypeError):
        pass
    if spec.__gtype__.name == 'GimpParamChoice':
        try:
            choice = Gimp.param_spec_choice_get_choice(spec)
            d['type'] = 'choice'
            d['values'] = list(choice.list_nicks())
            d['default'] = Gimp.param_spec_choice_get_default(spec)
        except Exception:
            pass
    pt = _pytype(spec)
    if pt is not None and isinstance(pt, type):
        if issubclass(pt, Gimp.Image):
            d['json'] = 'image id (integer)'
        elif issubclass(pt, Gimp.Item):
            d['json'] = '%s id (integer)' % pt.__name__.lower()
        elif issubclass(pt, Gimp.Resource):
            d['json'] = '%s name (string)' % pt.__name__.lower()
        elif issubclass(pt, Gegl.Color):
            d['json'] = 'colour: "#rrggbb[aa]", CSS name or {r,g,b,a}'
        elif issubclass(pt, Gio.File):
            d['json'] = 'absolute file path (string)'
        elif issubclass(pt, Gimp.Unit):
            d['json'] = 'unit: "pixel", "inch", "mm", "point", "pica", "percent" or unit id'
        elif issubclass(pt, Gimp.Display):
            d['json'] = 'display id (integer)'
    if vt.name in ('GimpInt32Array', 'GimpDoubleArray', 'GStrv', 'GimpCoreObjectArray',
                   'GimpColorArray'):
        d['json'] = {'GimpInt32Array': 'array of integers',
                     'GimpDoubleArray': 'array of numbers',
                     'GStrv': 'array of strings',
                     'GimpCoreObjectArray': 'array of item/image ids',
                     'GimpColorArray': 'array of colours'}[vt.name]
    return d


def _unit_from_json(value):
    if isinstance(value, int) and not isinstance(value, bool):
        unit = Gimp.Unit.get_by_id(value)
        if unit is None:
            raise ToolError('unknown unit id %d' % value)
        return unit
    if isinstance(value, str):
        key = value.strip().lower()
        aliases = {'px': 'pixel', 'pixels': 'pixel', 'in': 'inch', 'inches': 'inch',
                   'millimeter': 'mm', 'pt': 'point', 'points': 'point', '%': 'percent'}
        key = aliases.get(key, key)
        fn = getattr(Gimp.Unit, key, None)
        if callable(fn) and key in ('pixel', 'inch', 'mm', 'point', 'pica', 'percent'):
            return fn()
    raise ToolError('unknown unit %r' % (value,))


def _object_from_json(pt, value, what):
    if issubclass(pt, Gegl.Color):
        return parse_color(value)
    if issubclass(pt, Gio.File):
        if not isinstance(value, str):
            raise ToolError('%s: file must be a path string' % what)
        if '://' in value:
            return Gio.File.new_for_uri(value)
        return Gio.File.new_for_path(value)
    if issubclass(pt, Gimp.Unit):
        return _unit_from_json(value)
    if issubclass(pt, Gimp.Resource):
        if isinstance(value, int) and not isinstance(value, bool):
            res = pt.get_by_id(value) if hasattr(pt, 'get_by_id') else None
        elif isinstance(value, str):
            res = pt.get_by_name(value)
        else:
            res = None
        if res is None:
            raise ToolError('%s: no %s named %r' % (what, pt.__name__.lower(), value))
        return res
    if isinstance(value, dict) and 'id' in value:
        value = value['id']
    if isinstance(value, bool) or not isinstance(value, int):
        raise ToolError('%s: expected an integer id' % what)
    if issubclass(pt, Gimp.Image):
        return get_image(value)
    if issubclass(pt, Gimp.Item):
        return get_item(value, pt, pt.__name__.lower())
    if issubclass(pt, Gimp.Display):
        disp = Gimp.Display.get_by_id(value)
        if disp is None:
            raise ToolError('%s: no display with id %d' % (what, value))
        return disp
    if pt.__name__ == 'DrawableFilter' or issubclass(pt, getattr(Gimp, 'DrawableFilter', ())):
        f = Gimp.DrawableFilter.get_by_id(value)
        if f is None:
            raise ToolError('%s: no filter with id %d' % (what, value))
        return f
    raise ToolError('%s: objects of type %s are not supported over MCP' % (what, pt.__name__))


def set_config_arg(config, spec, value):
    """Convert JSON @value for @spec and store it in the procedure config."""
    what = spec.name
    vt = spec.value_type
    tname = vt.name
    fund = GObject.type_fundamental(vt)
    if value is None:
        config.set_property(spec.name, None)
        return
    if tname == 'GimpCoreObjectArray':
        if not isinstance(value, list):
            raise ToolError('%s: expected an array of ids' % what)
        objs = []
        for v in value:
            if isinstance(v, dict) and 'id' in v:
                v = v['id']
            if isinstance(v, bool) or not isinstance(v, int):
                raise ToolError('%s: expected integer ids' % what)
            obj = Gimp.Item.get_by_id(v)
            if obj is None:
                obj = Gimp.Image.get_by_id(v)
            if obj is None:
                raise ToolError('%s: no item or image with id %d' % (what, v))
            objs.append(obj)
        config.set_core_object_array(spec.name, objs)
        return
    if tname == 'GimpColorArray':
        if not isinstance(value, list):
            raise ToolError('%s: expected an array of colours' % what)
        config.set_color_array(spec.name, [parse_color(v) for v in value])
        return
    if tname in ('GimpInt32Array', 'GimpDoubleArray'):
        if not isinstance(value, list):
            raise ToolError('%s: expected an array' % what)
        if tname == 'GimpInt32Array':
            nums = [_check_type(v, int, what) for v in value]
        else:
            nums = [_check_type(v, float, what) for v in value]
        gv = GObject.Value()
        gv.init(vt)
        if tname == 'GimpInt32Array':
            Gimp.value_set_int32_array(gv, nums)
        else:
            Gimp.value_set_double_array(gv, nums)
        config.set_property(spec.name, gv.get_boxed() if hasattr(gv, 'get_boxed') else gv)
        return
    if tname == 'GStrv':
        if not isinstance(value, list) or not all(isinstance(v, str) for v in value):
            raise ToolError('%s: expected an array of strings' % what)
        config.set_property(spec.name, value)
        return
    if spec.__gtype__.name == 'GimpParamChoice':
        if not isinstance(value, str):
            raise ToolError('%s: expected one of the choice names (see pdb_describe)' % what)
        config.set_property(spec.name, value)
        return
    if fund == GObject.TYPE_BOOLEAN:
        config.set_property(spec.name, _check_type(value, bool, what))
    elif fund in (GObject.TYPE_INT, GObject.TYPE_UINT, GObject.TYPE_INT64, GObject.TYPE_UINT64,
                  GObject.TYPE_LONG, GObject.TYPE_ULONG, GObject.TYPE_CHAR, GObject.TYPE_UCHAR):
        config.set_property(spec.name, _check_type(value, int, what))
    elif fund in (GObject.TYPE_DOUBLE, GObject.TYPE_FLOAT):
        config.set_property(spec.name, _check_type(value, float, what))
    elif fund == GObject.TYPE_STRING:
        config.set_property(spec.name, _check_type(value, str, what))
    elif fund == GObject.TYPE_ENUM:
        config.set_property(spec.name, _enum_member(_enum_class(spec), value, what))
    elif fund == GObject.TYPE_FLAGS:
        config.set_property(spec.name, _check_type(value, int, what))
    elif fund == GObject.TYPE_OBJECT or fund == GObject.TYPE_INTERFACE:
        pt = _pytype(spec)
        if pt is None:
            raise ToolError('%s: unsupported type %s' % (what, tname))
        config.set_property(spec.name, _object_from_json(pt, value, what))
    else:
        raise ToolError('%s: arguments of type %s are not supported over MCP' % (what, tname))


def _boxed_to_list(value, type_name, getter):
    gv = GObject.Value()
    gv.init(GObject.type_from_name(type_name))
    gv.set_boxed(value)
    return list(getter(gv) or [])


def _return_value(values, index, spec):
    """Read return value *index* of a Gimp.ValueArray as a Python value.

    Boxed array types come back from ValueArray.index() as opaque
    gobject.GBoxed, so read them with the typed accessors instead."""
    tname = spec.value_type.name
    try:
        if tname == 'GimpCoreObjectArray':
            return list(values.get_core_object_array(index) or [])
        if tname == 'GimpColorArray':
            return list(values.get_color_array(index) or [])
        value = values.index(index)
        if tname == 'GimpInt32Array':
            Gimp.Int32Array  # make sure the GType is registered
            return _boxed_to_list(value, tname, Gimp.value_get_int32_array)
        if tname == 'GimpDoubleArray':
            Gimp.DoubleArray
            return _boxed_to_list(value, tname, Gimp.value_get_double_array)
        return value
    except Exception as e:  # never fail the whole call on one odd return
        return '<unconvertible %s: %s>' % (tname, e)


def value_to_json(value, depth=0):
    if depth > 6:
        return repr(value)
    if value is None or isinstance(value, (bool, str)):
        return value
    if isinstance(value, GObject.GEnum):
        return _enum_out(value)
    if isinstance(value, GObject.GFlags):
        return int(value)
    if isinstance(value, (int, float)):
        return value
    if isinstance(value, Gimp.Image):
        return {'type': 'image', 'id': value.get_id(), 'name': value.get_name()}
    if isinstance(value, Gimp.Item):
        return {'type': type(value).__name__.lower(), 'id': value.get_id(), 'name': value.get_name()}
    if isinstance(value, Gimp.Display):
        return {'type': 'display', 'id': value.get_id()}
    if isinstance(value, Gegl.Color):
        return color_out(value)
    if isinstance(value, Gio.File):
        return _file_path(value)
    if isinstance(value, Gimp.Resource):
        return {'type': type(value).__name__.lower(), 'name': value.get_name()}
    if isinstance(value, Gimp.Unit):
        return value.get_name()
    if isinstance(value, GLib.Bytes):
        data = value.get_data() or b''
        if len(data) <= 65536:
            return {'type': 'bytes', 'base64': base64.b64encode(data).decode('ascii')}
        return {'type': 'bytes', 'length': len(data)}
    if isinstance(value, (bytes, bytearray)):
        return {'type': 'bytes', 'base64': base64.b64encode(bytes(value)).decode('ascii')}
    if isinstance(value, (list, tuple)):
        return [value_to_json(v, depth + 1) for v in value]
    try:
        return repr(value)
    except Exception:
        return '<%s>' % type(value).__name__


# ---------------------------------------------------------------------------
# Permissions

# pdb_call permission policy
#
#   read-only: pure core query procedures only (pdb_is_query).
#   edit:      queries, plus core (INTERNAL) procedures from the families
#              below that act on images, items or the bridge's own PDB
#              context, and take no file argument.  Everything else --
#              plug-ins (filters, file formats, Script-Fu, Python-Fu),
#              file I/O, preferences (gimprc), the PDB itself, global
#              resources (brushes, palettes, fonts, ...), clipboard
#              buffers, displays, help, quit -- needs "full".  Unknown
#              procedures are denied by default.
#   full:      anything except the bridge's own procedures.
#
# gimp-context-* procedures: every tool call runs on a context the bridge
# pushes (Gimp.context_push) and pops afterwards.  The plug-in's base
# context is created with set_parent TRUE and shares the user's paint
# options (app/pdb/gimppdbcontext.c), a pushed one is created with FALSE
# and duplicates them (app/plug-in/gimpplugin-context.c), so these setters
# never reach the user's tool options and last for one call only.
# gimp-context-push/pop themselves need "full" so a call cannot pop the
# bridge's context off the stack.
EDIT_FAMILIES = (
    'gimp-image-', 'gimp-layer-', 'gimp-drawable-', 'gimp-item-', 'gimp-channel-',
    'gimp-selection-', 'gimp-path-', 'gimp-text-layer-', 'gimp-text-', 'gimp-group-layer-',
    'gimp-floating-sel-', 'gimp-context-',
)

# Core procedures inside those families that still need "full": they set
# file names (which would redefine "the image's folder"), mark images
# clean, or switch undo off/around (which would defeat one-call-one-undo).
EDIT_DENY = frozenset((
    'gimp-image-set-file', 'gimp-image-clean-all',
    'gimp-image-undo-disable', 'gimp-image-undo-enable', 'gimp-image-undo-freeze',
    'gimp-image-undo-thaw', 'gimp-image-undo-group-start', 'gimp-image-undo-group-end',
    'gimp-image-import-paths-from-file', 'gimp-image-export-path-to-file',
    'gimp-image-set-color-profile-from-file', 'gimp-image-set-simulation-profile-from-file',
    'gimp-image-convert-color-profile-from-file',
    'gimp-context-push', 'gimp-context-pop',
))

# Never callable through pdb_call, at any level.
NEVER = ('extension-gaimp-mcp',)

# String argument names that suggest a file system path.
_PATHISH = re.compile(r'(file|uri|url|dir|folder|filename|path-name)', re.I)


def _has_file_args(proc):
    for spec in proc.get_arguments():
        vt = spec.value_type
        if vt.is_a(Gio.File.__gtype__):
            return True
        if GObject.type_fundamental(vt) == GObject.TYPE_STRING and _PATHISH.search(spec.name):
            return True
    return False


def _file_action(spec):
    """GimpFileChooserAction of a GFile argument (ANY if unknown)."""
    try:
        return Gimp.param_spec_file_get_action(spec)
    except Exception:
        return Gimp.FileChooserAction.ANY


def pdb_required_level(name, proc):
    """Lowest permission level at which pdb_call may run @proc, or None."""
    if name.startswith(TEMP_PROC_PREFIX) or name in NEVER:
        return None
    if pdb_is_query(name, proc):
        return 'read-only'
    if (proc.get_proc_type() == Gimp.PDBProcType.INTERNAL and name.startswith(EDIT_FAMILIES)
            and name not in EDIT_DENY and not _has_file_args(proc)):
        return 'edit'
    return 'full'


# Read-only rule for pdb_call: an internal (core) procedure whose name
# contains a query verb and no mutating verb.  Everything else is denied.
_QUERY_WORDS = {'get', 'is', 'has', 'list', 'query', 'exists', 'bounds', 'histogram',
                'valid', 'info', 'details', 'available', 'search', 'count', 'value', 'proc',
                'lookup', 'find'}
_MUTATING_WORDS = {'set', 'new', 'delete', 'remove', 'add', 'insert', 'save', 'export',
                   'load', 'create', 'duplicate', 'copy', 'cut', 'paste', 'clear', 'fill',
                   'run', 'undo', 'redo', 'merge', 'flatten', 'scale', 'crop', 'resize',
                   'rotate', 'flip', 'transform', 'select', 'stroke', 'apply', 'refresh',
                   'reorder', 'raise', 'lower', 'attach', 'detach', 'clean', 'push', 'pop',
                   'enable', 'disable', 'freeze', 'thaw', 'install', 'register', 'flush',
                   'quit', 'temp', 'rename', 'import', 'gimprc', 'dump', 'invert'}


def pdb_is_query(name, proc):
    words = set(name.split('-'))
    if words & _MUTATING_WORDS or not words & _QUERY_WORDS:
        return False
    if _has_file_args(proc):
        return False
    if name in ('gimp-pdb-get-data', 'gimp-pdb-get-data-size'):
        return True
    return proc.get_proc_type() == Gimp.PDBProcType.INTERNAL


# ---------------------------------------------------------------------------
# Tool registry


class Tool:
    def __init__(self, name, title, description, schema, handler, level='read-only',
                 mutating=False, undo=False, destructive=False, idempotent=False, required=()):
        self.name = name
        self.title = title
        self.description = description
        self.schema = schema
        self.handler = handler
        self.level = level
        self.mutating = mutating
        self.undo = undo
        self.destructive = destructive
        self.idempotent = idempotent
        self.required = required

    def to_mcp(self):
        schema = {'type': 'object', 'properties': self.schema, 'additionalProperties': False}
        if self.required:
            schema['required'] = list(self.required)
        desc = self.description
        if self.level != 'read-only':
            desc += ' [permission: %s]' % self.level
        return {
            'name': self.name,
            'title': self.title,
            'description': desc,
            'inputSchema': schema,
            'annotations': {
                'title': self.title,
                'readOnlyHint': not self.mutating,
                'destructiveHint': self.destructive,
                'idempotentHint': self.idempotent,
                'openWorldHint': False,
            },
        }


_ID = {'type': 'integer', 'description': 'Image id (from list_images / new_image). '
                                         'May be omitted when exactly one image is open.'}
_LAYER = {'type': 'integer', 'description': 'Layer id (from image_info)'}
_DRAWABLE = {'type': 'integer', 'description': 'Drawable (layer/channel/mask) id; '
                                               'defaults to the selected drawable'}
_COLOR = {'description': 'Colour: "#rrggbb", "#rrggbbaa", a CSS name/function, '
                         'or {"r","g","b","a"} (0..1 or 0..255)',
          'anyOf': [{'type': 'string'}, {'type': 'object'}]}
_OP = {'type': 'string', 'enum': ['replace', 'add', 'subtract', 'intersect'],
       'description': 'How to combine with the existing selection (default replace)'}
_RECT = {'x': {'type': 'number'}, 'y': {'type': 'number'},
         'width': {'type': 'number', 'exclusiveMinimum': 0},
         'height': {'type': 'number', 'exclusiveMinimum': 0}}


INSTRUCTIONS = """\
You are connected to a running GAIMP (an AI-native GIMP 3 fork).

* Images, layers and other items are addressed by integer ids. Start with \
list_images or new_image, then image_info(image_id) for the layer tree \
(ids, names, visibility, opacity, offsets, selection, dirty flag).
* Look at your work: render_view(image_id[, layer_id]) returns a PNG of \
the composited image (or one layer) and never changes the image. The \
same picture is the resource gaimp://image/{id}/composite.png.
* Every editing tool call is a single undo step labelled "Agent: <tool>" \
in GAIMP's undo history; undo(image_id)/redo(image_id) step through it, \
and the human can do the same from the Edit menu.
* fill_selection, apply_filter and other drawable tools act on the \
selected drawable unless you pass drawable_id. Selections limit fills \
and filters; select_none clears it.
* Anything without a dedicated tool is reachable through the procedural \
database: pdb_search(query) -> pdb_describe(name) -> pdb_call(name, args). \
Pass images/items as ids, colours as "#rrggbb", files as absolute paths; \
run-mode defaults to non-interactive.
* apply_filter(drawable_id, operation, params) adds a non-destructive \
GEGL filter (e.g. "gegl:gaussian-blur" with {"std-dev-x": 4}); \
list_filters(query) finds operation names.
* Exports never overwrite an existing file unless you pass \
overwrite: true. At the "edit" level files can only be written to the \
folder the user opened the image from or to a folder listed in \
export_dirs, and open_image only reads from export_dirs/open_dirs; \
nothing can ever be written into GAIMP's configuration folder.
* pdb_call at "edit" covers image/layer/selection/path/text/context \
procedures without file arguments; plug-ins, file procedures and \
global settings need "full" (pdb_describe shows min_level). \
gimp-context-set-* (colours, brush, ...) only lasts for the call it is \
made in, so pass colours to the curated tools (fill_selection, ...).
* The user picks the permission level (read-only, edit, full); a refused \
call says which level it needs. Do not try to work around refusals.
* Calls are logged in GAIMP's agent activity log.
"""


class Backend:
    """Implements the MCP tool surface for gaimp_mcp_server.McpCore."""

    def __init__(self, plugin, runner):
        self.plugin = plugin
        self.runner = runner
        self.tools = {}
        # image id -> frozenset of real folders the image came from
        self.origin_dirs = {}
        self._register()

    # interface used by McpCore -------------------------------------------

    def instructions(self):
        return INSTRUCTIONS

    def has_tool(self, name):
        return name in self.tools

    def list_tools(self, permission):
        out = []
        rank = LEVEL_RANK.get(permission, 0)
        for tool in self.tools.values():
            # Only advertise what the current level can actually run.
            if LEVEL_RANK[tool.level] > rank:
                continue
            out.append(tool.to_mcp())
        return out

    def call_tool(self, name, args, settings, record=None):
        tool = self.tools[name]
        level = settings['permission']
        if LEVEL_RANK[level] < LEVEL_RANK[tool.level]:
            raise ToolError('permission denied: %s needs permission level "%s" but GAIMP is set '
                            'to "%s". Ask the user to change it in the gaimp-mcp settings.'
                            % (name, tool.level, level))
        # Light schema check: unknown keys and required keys.
        unknown = set(args) - set(tool.schema)
        if unknown:
            raise RpcError(INVALID_PARAMS, '%s: unknown argument(s): %s'
                           % (name, ', '.join(sorted(unknown))))
        missing = [k for k in tool.required if k not in args]
        if missing:
            raise RpcError(INVALID_PARAMS, '%s: missing required argument(s): %s'
                           % (name, ', '.join(missing)))
        ctx = {'settings': settings, 'level': level, 'tool': tool}

        def work():
            # Images that exist before the call were opened by the human
            # (or by an earlier call, already noted); images that appear
            # during it were created by the agent and earn no origin.
            self._note_images(earn_origin=True)
            # Run the tool on a pushed PDB context: the bridge's base
            # context shares the user's paint options, a pushed one gets
            # its own copy (app/plug-in/gimpplugin-context.c), so
            # gimp-context-* changes never reach the user's tool options
            # and never outlive the call.
            # Without a pushed context the call would run on the shared
            # one, so refuse it instead.
            if not Gimp.context_push():
                raise ToolError('%s refused: GAIMP could not give the call its own '
                                'PDB context; nothing was run' % name)
            try:
                try:
                    result = tool.handler(args, ctx)
                except BaseException:
                    # Note the images the call created anyway, but if
                    # that fails too, the handler's error is the one the
                    # agent sees; the second is only logged.
                    try:
                        self._note_images(earn_origin=False)
                    except Exception as note_error:  # noqa: BLE001
                        sys.stderr.write('gaimp-mcp: %s: noting images also failed: %s\n'
                                         % (name, ascii(note_error)))
                    raise
                # Note the images the call created while its context is
                # still pushed, and before the pop can fail.
                self._note_images(earn_origin=False)
                return result
            finally:
                Gimp.context_pop()

        try:
            result = self.runner.run(work, settings['call_timeout'])
        except ToolError:
            raise
        except GLib.Error as e:
            raise ToolError('%s failed: %s' % (name, e.message))
        finally:
            if record is not None and 'undo_step' in ctx:
                record['undo_step'] = ctx['undo_step']
        if isinstance(result, tuple):
            return result
        return [{'type': 'text', 'text': json.dumps(result, indent=1, default=str)}], \
            (result if isinstance(result, dict) else {'result': result})

    def list_resources(self):
        def work():
            return [{'uri': 'gaimp://image/%d/composite.png' % img.get_id(),
                     'name': 'image-%d-composite' % img.get_id(),
                     'title': '%s (composite)' % img.get_name(),
                     'mimeType': 'image/png'} for img in Gimp.get_images()]
        return self.runner.run(work, 30)

    def list_resource_templates(self):
        return [{'uriTemplate': 'gaimp://image/{id}/composite.png',
                 'name': 'image-composite',
                 'title': 'Composited image preview',
                 'description': 'PNG of the flattened image, at most 1024 px on its long side',
                 'mimeType': 'image/png'}]

    def read_resource(self, uri, settings):
        m = re.fullmatch(r'gaimp://image/(\d+)/composite\.png', uri)
        if not m:
            raise ToolError('unknown resource %s' % uri)

        def work():
            image = get_image(int(m.group(1)))
            png, _w, _h = render_png(image, None, THUMBNAIL_MAX)
            return png
        png = self.runner.run(work, settings['call_timeout'])
        return [{'uri': uri, 'mimeType': 'image/png',
                 'blob': base64.b64encode(png).decode('ascii')}]

    # helpers --------------------------------------------------------------

    def _undoable(self, ctx, image, fn):
        """Run fn() as one undo step on image, labelled after the tool."""
        try:
            return self.plugin.run_undo_step(image, ctx['tool'].name, fn)
        finally:
            ctx['undo_step'] = getattr(self.plugin, 'last_undo_label', None) or 'unlabelled'

    # write policy ---------------------------------------------------------

    @staticmethod
    def forbidden_roots():
        """Folders no agent write may ever land in, at any permission level:
        the GAIMP config dir (gimprc, plug-in settings, scripts, ...) and the
        bridge's own config dir inside it (token, settings.json)."""
        roots = set()
        for d in (Gimp.directory(), os.path.join(Gimp.directory(), 'gaimp-mcp')):
            if d:
                roots.add(os.path.normcase(os.path.realpath(d)))
                roots.add(os.path.normcase(os.path.abspath(d)))
        return roots

    @staticmethod
    def _inside(path, root):
        path = os.path.normcase(path)
        root = os.path.normcase(root).rstrip(os.sep) or os.sep
        return path == root or path.startswith(root.rstrip(os.sep) + os.sep)

    def _in_forbidden(self, path):
        return any(self._inside(path, r) for r in self.forbidden_roots())

    def _note_images(self, earn_origin):
        """Remember each image's load folder the first time the bridge sees
        it.  Only images that already existed when an agent call started
        (opened by the human) earn one; images that appear during a call
        were created or opened by the agent and get none.  Later
        agent-settable state (gimp-image-set-file, exports) never changes
        what counts as "the image's folder"."""
        for image in Gimp.get_images():
            iid = image.get_id()
            if iid not in self.origin_dirs:
                dirs = image_dirs(image, include_exported=False) if earn_origin else ()
                self.origin_dirs[iid] = frozenset(dirs)

    def _check_write(self, ctx, path, image, overwrite, sidecars=()):
        """Validate a file the bridge is about to write; return the path to use.

        The returned path has every parent folder resolved, so the caller
        writes exactly what was checked.  A symlink as the final component
        is refused.  @sidecars are extra suffixes the writer also creates
        next to the file (e.g. ".pal").
        """
        if not isinstance(path, str) or not path:
            raise ToolError('path must be a non-empty string')
        if '://' in path:
            raise ToolError('only local file paths are supported for writing: %s' % path)
        if not os.path.isabs(path):
            raise ToolError('path must be absolute: %s' % path)
        level = ctx['level']
        if level == 'read-only':
            raise ToolError('permission denied: writing files needs permission level "edit"')
        path = os.path.normpath(path)
        parent = os.path.realpath(os.path.dirname(path))
        base = os.path.basename(path)
        if not base or base in ('.', '..'):
            raise ToolError('not a file name: %s' % path)
        real = os.path.join(parent, base)
        if self._in_forbidden(real) or self._in_forbidden(os.path.abspath(path)):
            raise ToolError('permission denied: %s is inside the GAIMP configuration folder; '
                            'agents may never write there' % path)
        if not os.path.isdir(parent):
            raise ToolError('folder does not exist: %s' % os.path.dirname(path))
        if level != 'full':
            # The image's own folder: that exact folder only, not below it.
            origins = set(self.origin_dirs.get(image.get_id(), ())) if image is not None else set()
            ok = any(os.path.normcase(parent) == os.path.normcase(d) for d in origins
                     if not self._in_forbidden(d))
            # export_dirs: the folder and everything below it.
            ok = ok or any(self._inside(parent, d) for d in self._setting_dirs(ctx, 'export_dirs'))
            if not ok:
                raise ToolError(
                    'permission denied: at level "edit" files can only be written to the folder '
                    'the user opened the image from, or to a folder listed in "export_dirs" in '
                    'the gaimp-mcp settings.json (none matches %s). Ask the user to add an '
                    'export folder, or to switch to level "full".' % os.path.dirname(path))
        for target in [real] + [real + sfx for sfx in sidecars]:
            if os.path.islink(target):
                raise ToolError('refusing to write through a symbolic link: %s' % target)
            if os.path.lexists(target):
                if os.path.isdir(target):
                    raise ToolError('%s is a folder' % target)
                if not overwrite:
                    raise ToolError('refusing to overwrite existing file %s (pass overwrite: true)'
                                    % target)
        return real

    def _setting_dirs(self, ctx, key):
        """Resolved absolute folders from a list setting, minus any inside
        the configuration folders."""
        dirs = {os.path.realpath(d) for d in ctx['settings'].get(key, ()) if os.path.isabs(d)}
        return {d for d in dirs if not self._in_forbidden(d)}

    def _check_folder(self, ctx, path):
        """Validate a folder a procedure will write into (Script-Fu
        SF-DIRNAME and similar); return its resolved path."""
        if '://' in path or not os.path.isabs(path):
            raise ToolError('folder must be an absolute local path: %s' % path)
        if ctx['level'] != 'full':
            raise ToolError('permission denied: procedures that write into a folder need '
                            'permission level "full"')
        real = os.path.realpath(path)
        if self._in_forbidden(real) or self._in_forbidden(os.path.abspath(path)):
            raise ToolError('permission denied: %s is inside the GAIMP configuration folder; '
                            'agents may never write there' % path)
        if not os.path.isdir(real):
            raise ToolError('folder does not exist: %s' % path)
        return real

    def _check_string_arg(self, name, value):
        """At full level plug-ins may take folder/file names as plain strings
        (Script-Fu SF-DIRNAME, SF-FILENAME, ...).  Refuse any string that
        points into the configuration folders."""
        if not isinstance(value, str) or not value:
            return
        candidates = [value]
        if value.startswith('file://'):
            candidates.append(urllib.parse.unquote(value[len('file://'):]))
        for v in candidates:
            if os.path.isabs(v):
                if self._in_forbidden(os.path.realpath(v)) or self._in_forbidden(os.path.abspath(v)):
                    raise ToolError('permission denied: argument %s points into the GAIMP '
                                    'configuration folder' % name)
        low = os.path.normcase(value)
        for root in self.forbidden_roots():
            if root in low:
                raise ToolError('permission denied: argument %s points into the GAIMP '
                                'configuration folder' % name)

    # registration ---------------------------------------------------------

    def _add(self, *args, **kwargs):
        tool = Tool(*args, **kwargs)
        self.tools[tool.name] = tool

    def _register(self):
        A = self._add
        A('list_images', 'List images', 'List open images with ids, names, sizes and files.',
          {}, self.t_list_images, idempotent=True)
        A('image_info', 'Image info',
          'Size, mode, precision, resolution, layer tree (ids, names, visibility, opacity, '
          'offsets, filters), selection bounds and dirty flag of an image.',
          {'image_id': _ID}, self.t_image_info, idempotent=True)
        A('render_view', 'Render view',
          'Return a PNG preview of the composited image, or of a single layer, scaled to fit '
          'max_size (<= 1024). Does not modify the image or its undo history.',
          {'image_id': _ID, 'layer_id': _LAYER,
           'max_size': {'type': 'integer', 'minimum': 1, 'maximum': 1024, 'default': 1024}},
          self.t_render_view, idempotent=True)
        A('new_image', 'New image', 'Create a new image with one filled background layer.',
          {'width': {'type': 'integer', 'minimum': 1, 'maximum': 524288},
           'height': {'type': 'integer', 'minimum': 1, 'maximum': 524288},
           'mode': {'type': 'string', 'enum': ['rgb', 'gray'], 'default': 'rgb'},
           'fill': {'type': 'string', 'default': 'white',
                    'enum': ['white', 'black', 'transparent', 'foreground', 'background']},
           'name': {'type': 'string', 'description': 'Background layer name'}},
          self.t_new_image, level='edit', mutating=True, required=('width', 'height'))
        A('open_image', 'Open image', 'Load an image file (any format GAIMP can read).',
          {'path': {'type': 'string', 'description': 'Absolute path'}},
          self.t_open_image, level='edit', mutating=True, required=('path',))
        A('add_layer', 'Add layer', 'Add a new raster layer (transparent by default).',
          {'image_id': _ID, 'name': {'type': 'string', 'default': 'Layer'},
           'width': {'type': 'integer', 'minimum': 1}, 'height': {'type': 'integer', 'minimum': 1},
           'offset_x': {'type': 'integer'}, 'offset_y': {'type': 'integer'},
           'fill': {'type': 'string', 'default': 'transparent',
                    'enum': ['white', 'black', 'transparent', 'foreground', 'background']},
           'opacity': {'type': 'number', 'minimum': 0, 'maximum': 100, 'default': 100},
           'mode': {'type': 'string', 'description': 'Layer mode, e.g. normal, multiply, screen'},
           'parent_id': {'type': 'integer', 'description': 'Layer group to insert into'},
           'position': {'type': 'integer', 'default': 0,
                        'description': 'Stack position, 0 = top'}},
          self.t_add_layer, level='edit', mutating=True, undo=True)
        A('delete_layer', 'Delete layer', 'Remove a layer from its image.',
          {'layer_id': _LAYER}, self.t_delete_layer, level='edit', mutating=True, undo=True,
          destructive=True, required=('layer_id',))
        A('set_layer_props', 'Set layer properties',
          'Change a layer\'s name, visibility, opacity (0-100), offsets or mode.',
          {'layer_id': _LAYER, 'name': {'type': 'string'}, 'visible': {'type': 'boolean'},
           'opacity': {'type': 'number', 'minimum': 0, 'maximum': 100},
           'offset_x': {'type': 'integer'}, 'offset_y': {'type': 'integer'},
           'mode': {'type': 'string'}},
          self.t_set_layer_props, level='edit', mutating=True, undo=True, required=('layer_id',))
        sel = dict(_RECT)
        sel.update({'image_id': _ID, 'operation': _OP})
        A('select_rect', 'Select rectangle', 'Make a rectangular selection.',
          sel, self.t_select_rect, level='edit', mutating=True, undo=True,
          required=('x', 'y', 'width', 'height'))
        A('select_ellipse', 'Select ellipse', 'Make an elliptical selection in the given box.',
          dict(sel), self.t_select_ellipse, level='edit', mutating=True, undo=True,
          required=('x', 'y', 'width', 'height'))
        A('select_none', 'Select none', 'Clear the selection.',
          {'image_id': _ID}, self.t_select_none, level='edit', mutating=True, undo=True)
        A('select_all', 'Select all', 'Select the whole canvas.',
          {'image_id': _ID}, self.t_select_all, level='edit', mutating=True, undo=True)
        A('fill_selection', 'Fill selection',
          'Fill the selection (or the whole drawable if nothing is selected) with a colour.',
          {'image_id': _ID, 'drawable_id': _DRAWABLE, 'color': _COLOR},
          self.t_fill_selection, level='edit', mutating=True, undo=True, required=('color',))
        A('list_filters', 'List filters',
          'List GEGL operation names usable with apply_filter, optionally filtered by a '
          'substring; with exactly one match its parameters are described.',
          {'query': {'type': 'string'}}, self.t_list_filters, idempotent=True)
        A('apply_filter', 'Apply filter',
          'Add a non-destructive GEGL filter to a drawable (or merge it destructively with '
          'merge: true). params are the operation\'s properties, see list_filters.',
          {'image_id': _ID, 'drawable_id': _DRAWABLE,
           'operation': {'type': 'string', 'description': 'e.g. gegl:gaussian-blur'},
           'params': {'type': 'object'}, 'name': {'type': 'string'},
           'opacity': {'type': 'number', 'minimum': 0, 'maximum': 1},
           'blend_mode': {'type': 'string'},
           'merge': {'type': 'boolean', 'default': False}},
          self.t_apply_filter, level='edit', mutating=True, undo=True, required=('operation',))
        A('add_text_layer', 'Add text layer', 'Add a text layer.',
          {'image_id': _ID, 'text': {'type': 'string'},
           'x': {'type': 'number', 'default': 0}, 'y': {'type': 'number', 'default': 0},
           'font': {'type': 'string', 'description': 'Font name (default: context font)'},
           'size': {'type': 'number', 'exclusiveMinimum': 0, 'default': 32,
                    'description': 'Size in pixels'},
           'color': _COLOR},
          self.t_add_text_layer, level='edit', mutating=True, undo=True, required=('text',))
        A('scale_image', 'Scale image',
          'Scale the whole image; give width and/or height (the other keeps the aspect ratio).',
          {'image_id': _ID, 'width': {'type': 'integer', 'minimum': 1},
           'height': {'type': 'integer', 'minimum': 1},
           'interpolation': {'type': 'string', 'enum': ['none', 'linear', 'cubic', 'nohalo', 'lohalo']}},
          self.t_scale_image, level='edit', mutating=True, undo=True, destructive=True)
        crop = dict(_RECT)
        crop['image_id'] = _ID
        A('crop', 'Crop image', 'Crop the canvas to a rectangle.',
          crop, self.t_crop, level='edit', mutating=True, undo=True, destructive=True,
          required=('x', 'y', 'width', 'height'))
        A('undo', 'Undo', 'Undo the last step of an image (agent or human). GAIMP reports success '
          'even when there is nothing left to undo, so check the result with render_view '
          'or image_info.',
          {'image_id': _ID}, self.t_undo, level='edit', mutating=True)
        A('redo', 'Redo', 'Redo the last undone step of an image. Like undo, this succeeds (as a no-op) '
          'when there is nothing to redo.',
          {'image_id': _ID}, self.t_redo, level='edit', mutating=True)
        A('export_image', 'Export image',
          'Export (flattened) to a file; the format follows the extension (.png, .jpg, .webp, '
          '.xcf, ...). Never overwrites unless overwrite is true.',
          {'image_id': _ID, 'path': {'type': 'string', 'description': 'Absolute path'},
           'overwrite': {'type': 'boolean', 'default': False}},
          self.t_export_image, level='edit', mutating=True, required=('path',))
        A('pdb_search', 'Search procedures',
          'Search the procedural database (every GAIMP command and plug-in) by name or '
          'description. Case-insensitive substring.',
          {'query': {'type': 'string'},
           'limit': {'type': 'integer', 'minimum': 1, 'maximum': 500, 'default': 50}},
          self.t_pdb_search, idempotent=True, required=('query',))
        A('pdb_describe', 'Describe procedure',
          'Arguments (names, types, defaults, ranges, choices) and return values of a PDB '
          'procedure.',
          {'name': {'type': 'string'}}, self.t_pdb_describe, idempotent=True, required=('name',))
        A('pdb_call', 'Call procedure',
          'Call a PDB procedure. args maps argument names (see pdb_describe) to JSON values: '
          'images/items as ids, colours as "#rrggbb", files as paths, enums by name. '
          'run-mode defaults to non-interactive. read-only allows pure core queries '
          '(get/is/has/list...); edit adds core image/layer/selection/path/text/context '
          'procedures without file arguments; everything else (plug-ins, file I/O, global '
          'settings) needs full. pdb_describe reports min_level.',
          {'name': {'type': 'string'}, 'args': {'type': 'object'},
           'overwrite': {'type': 'boolean', 'default': False,
                         'description': 'Allow file arguments to overwrite existing files'}},
          self.t_pdb_call, mutating=True, required=('name',))
        A('run_python', 'Run Python',
          'Run Python code inside the bridge with Gimp, Gegl, GLib and Gio imported. print() '
          'output is returned, as is the value assigned to `result`.',
          {'code': {'type': 'string'}}, self.t_run_python, level='full', mutating=True,
          destructive=True, required=('code',))

    # tool implementations (main thread) ---------------------------------

    def t_list_images(self, args, ctx):
        return {'images': [image_summary(img) for img in Gimp.get_images()]}

    def t_image_info(self, args, ctx):
        return image_full_info(get_image(_opt(args, 'image_id', int)))

    def t_render_view(self, args, ctx):
        image = get_image(_opt(args, 'image_id', int))
        layer = None
        if args.get('layer_id') is not None:
            layer = get_item(_check_type(args['layer_id'], int, 'layer_id'), Gimp.Drawable, 'drawable')
            if layer.get_image().get_id() != image.get_id():
                raise ToolError('layer %d does not belong to image %d' % (layer.get_id(), image.get_id()))
        max_size = _opt(args, 'max_size', int, THUMBNAIL_MAX)
        png, w, h = render_png(image, layer, max_size)
        desc = {'image_id': image.get_id(), 'layer_id': layer.get_id() if layer else None,
                'width': w, 'height': h,
                'source_width': (layer or image).get_width(),
                'source_height': (layer or image).get_height()}
        return ([{'type': 'image', 'data': base64.b64encode(png).decode('ascii'),
                  'mimeType': 'image/png'},
                 {'type': 'text', 'text': json.dumps(desc)}], desc)

    _FILL = {'white': 'WHITE', 'black': None, 'transparent': 'TRANSPARENT',
             'foreground': 'FOREGROUND', 'background': 'BACKGROUND'}

    def _fill_layer(self, layer, fill):
        if fill == 'black':
            Gimp.context_push()
            try:
                Gimp.context_set_foreground(parse_color('#000000'))
                layer.fill(Gimp.FillType.FOREGROUND)
            finally:
                Gimp.context_pop()
        elif fill == 'transparent':
            if layer.has_alpha():
                layer.fill(Gimp.FillType.TRANSPARENT)
        else:
            layer.fill(getattr(Gimp.FillType, self._FILL[fill]))

    def t_new_image(self, args, ctx):
        width = _require(args, 'width', int)
        height = _require(args, 'height', int)
        mode = _opt(args, 'mode', str, 'rgb')
        fill = _opt(args, 'fill', str, 'white')
        if mode not in ('rgb', 'gray'):
            raise ToolError('mode must be "rgb" or "gray"')
        if fill not in self._FILL:
            raise ToolError('fill must be one of %s' % ', '.join(self._FILL))
        base = Gimp.ImageBaseType.RGB if mode == 'rgb' else Gimp.ImageBaseType.GRAY
        alpha = fill == 'transparent'
        if mode == 'rgb':
            itype = Gimp.ImageType.RGBA_IMAGE if alpha else Gimp.ImageType.RGB_IMAGE
        else:
            itype = Gimp.ImageType.GRAYA_IMAGE if alpha else Gimp.ImageType.GRAY_IMAGE
        image = Gimp.Image.new(width, height, base)
        if image is None:
            raise ToolError('could not create a %dx%d image' % (width, height))
        # Building the initial layer is not an undo step, like File > New.
        image.undo_disable()
        try:
            layer = Gimp.Layer.new(image, _opt(args, 'name', str, 'Background'), width, height,
                                   itype, 100.0, Gimp.LayerMode.NORMAL)
            image.insert_layer(layer, None, 0)
            self._fill_layer(layer, fill)
        finally:
            image.undo_enable()
        image.clean_all()
        self.plugin.show_image(image)
        return image_full_info(image)

    def t_open_image(self, args, ctx):
        path = _require(args, 'path', str)
        if not os.path.isabs(path):
            raise ToolError('path must be absolute')
        if not os.path.isfile(path):
            raise ToolError('no such file: %s' % path)
        real = os.path.realpath(path)
        # The token lives in the config folder; never read from there.
        self._check_string_arg('path', real)
        self._check_string_arg('path', path)
        if ctx['level'] != 'full':
            # Otherwise open_image + render_view would read any image the
            # user can read.
            roots = self._setting_dirs(ctx, 'export_dirs') | self._setting_dirs(ctx, 'open_dirs')
            if not any(self._inside(os.path.dirname(real), d) for d in roots):
                raise ToolError(
                    'permission denied: at level "edit" images can only be opened from a folder '
                    'listed in "export_dirs" or "open_dirs" in the gaimp-mcp settings.json (none '
                    'matches %s). Ask the user to open it in GAIMP, to add the folder, or to '
                    'switch to level "full".' % os.path.dirname(path))
        image = Gimp.file_load(Gimp.RunMode.NONINTERACTIVE, Gio.File.new_for_path(real))
        if image is None:
            raise ToolError('GAIMP could not open %s' % path)
        # Agent-opened images earn no write folder of their own: writes go
        # to export_dirs (at "edit") like any image the agent created.
        self.origin_dirs[image.get_id()] = frozenset()
        self.plugin.show_image(image)
        return image_full_info(image)

    def t_add_layer(self, args, ctx):
        image = get_image(_opt(args, 'image_id', int))
        width = _opt(args, 'width', int, image.get_width())
        height = _opt(args, 'height', int, image.get_height())
        fill = _opt(args, 'fill', str, 'transparent')
        if fill not in self._FILL:
            raise ToolError('fill must be one of %s' % ', '.join(self._FILL))
        mode = _enum_member(Gimp.LayerMode, args['mode'], 'mode') if args.get('mode') else Gimp.LayerMode.NORMAL
        opacity = _opt(args, 'opacity', float, 100.0)
        parent = None
        if args.get('parent_id') is not None:
            parent = get_item(_check_type(args['parent_id'], int, 'parent_id'), Gimp.GroupLayer, 'layer group')
        base = image.get_base_type()
        if base == Gimp.ImageBaseType.GRAY:
            itype = Gimp.ImageType.GRAYA_IMAGE
        elif base == Gimp.ImageBaseType.INDEXED:
            itype = Gimp.ImageType.INDEXEDA_IMAGE
        else:
            itype = Gimp.ImageType.RGBA_IMAGE

        def do():
            layer = Gimp.Layer.new(image, _opt(args, 'name', str, 'Layer'), width, height,
                                   itype, opacity, mode)
            image.insert_layer(layer, parent, _opt(args, 'position', int, 0))
            layer.set_offsets(_opt(args, 'offset_x', int, 0), _opt(args, 'offset_y', int, 0))
            self._fill_layer(layer, fill)
            return layer
        layer = self._undoable(ctx, image, do)
        return item_info(layer)

    def t_delete_layer(self, args, ctx):
        layer = get_item(_require(args, 'layer_id', int), Gimp.Layer, 'layer')
        image = layer.get_image()
        info = {'deleted': layer.get_id(), 'name': layer.get_name()}
        self._undoable(ctx, image, lambda: image.remove_layer(layer))
        return info

    def t_set_layer_props(self, args, ctx):
        layer = get_item(_require(args, 'layer_id', int), Gimp.Layer, 'layer')
        image = layer.get_image()
        name = _opt(args, 'name', str)
        visible = _opt(args, 'visible', bool)
        opacity = _opt(args, 'opacity', float)
        if opacity is not None and not 0.0 <= opacity <= 100.0:
            raise ToolError('opacity must be between 0 and 100')
        mode = _enum_member(Gimp.LayerMode, args['mode'], 'mode') if args.get('mode') else None
        ox = _opt(args, 'offset_x', int)
        oy = _opt(args, 'offset_y', int)

        def do():
            if name is not None:
                layer.set_name(name)
            if visible is not None:
                layer.set_visible(visible)
            if opacity is not None:
                layer.set_opacity(opacity)
            if mode is not None:
                layer.set_mode(mode)
            if ox is not None or oy is not None:
                _ok, cx, cy = layer.get_offsets()
                layer.set_offsets(cx if ox is None else ox, cy if oy is None else oy)
        self._undoable(ctx, image, do)
        return item_info(layer)

    def _select_shape(self, args, ctx, method):
        image = get_image(_opt(args, 'image_id', int))
        op = _enum_member(Gimp.ChannelOps, _opt(args, 'operation', str, 'replace'), 'operation')
        x, y = _require(args, 'x', float), _require(args, 'y', float)
        w, h = _require(args, 'width', float), _require(args, 'height', float)
        if w <= 0 or h <= 0:
            raise ToolError('width and height must be positive')
        self._undoable(ctx, image, lambda: getattr(image, method)(op, x, y, w, h))
        return self._selection(image)

    def _selection(self, image):
        ok, non_empty, x1, y1, x2, y2 = Gimp.Selection.bounds(image)
        return {'image_id': image.get_id(),
                'selection': ({'x': x1, 'y': y1, 'width': x2 - x1, 'height': y2 - y1}
                              if non_empty else None)}

    def t_select_rect(self, args, ctx):
        return self._select_shape(args, ctx, 'select_rectangle')

    def t_select_ellipse(self, args, ctx):
        return self._select_shape(args, ctx, 'select_ellipse')

    def t_select_none(self, args, ctx):
        image = get_image(_opt(args, 'image_id', int))
        self._undoable(ctx, image, lambda: Gimp.Selection.none(image))
        return self._selection(image)

    def t_select_all(self, args, ctx):
        image = get_image(_opt(args, 'image_id', int))
        self._undoable(ctx, image, lambda: Gimp.Selection.all(image))
        return self._selection(image)

    def _drawable_arg(self, args):
        if args.get('drawable_id') is not None:
            drawable = get_item(_check_type(args['drawable_id'], int, 'drawable_id'),
                                Gimp.Drawable, 'drawable')
            image = drawable.get_image()
            if args.get('image_id') is not None and args['image_id'] != image.get_id():
                raise ToolError('drawable %d is not in image %s' % (drawable.get_id(), args['image_id']))
            return image, drawable
        image = get_image(_opt(args, 'image_id', int))
        return image, default_drawable(image)

    def t_fill_selection(self, args, ctx):
        image, drawable = self._drawable_arg(args)
        color = parse_color(args.get('color'))

        def do():
            Gimp.context_push()
            try:
                Gimp.context_set_foreground(color)
                drawable.edit_fill(Gimp.FillType.FOREGROUND)
            finally:
                Gimp.context_pop()
        self._undoable(ctx, image, do)
        return {'image_id': image.get_id(), 'drawable_id': drawable.get_id(),
                'color': color_out(color), 'selection': self._selection(image)['selection']}

    def t_list_filters(self, args, ctx):
        query = (_opt(args, 'query', str, '') or '').lower()
        ops = sorted(op for op in Gimp.DrawableFilter.operation_get_available() if query in op.lower())
        out = {'operations': ops[:400], 'count': len(ops)}
        exact = [op for op in ops if op.lower() == query]
        target = exact[0] if exact else (ops[0] if len(ops) == 1 else None)
        if target:
            try:
                details = Gimp.DrawableFilter.operation_get_details(target)
                out['details'] = value_to_json(details)
            except Exception:
                pass
            try:
                specs = Gimp.DrawableFilter.operation_get_pspecs(target)
                out['params'] = [spec_description(s) for s in specs]
            except Exception as e:
                out['params_error'] = str(e)
        return out

    def t_apply_filter(self, args, ctx):
        image, drawable = self._drawable_arg(args)
        operation = _require(args, 'operation', str)
        if operation not in Gimp.DrawableFilter.operation_get_available():
            raise ToolError('unknown filter operation %r (see list_filters)' % operation)
        params = _opt(args, 'params', dict, {})
        merge = _opt(args, 'merge', bool, False)
        opacity = _opt(args, 'opacity', float)
        blend = _enum_member(Gimp.LayerMode, args['blend_mode'], 'blend_mode') if args.get('blend_mode') else None

        def do():
            f = Gimp.DrawableFilter.new(drawable, operation, _opt(args, 'name', str))
            if f is None:
                raise ToolError('could not create filter %s' % operation)
            config = f.get_config()
            specs = {s.name: s for s in config.list_properties()}
            for key, value in params.items():
                spec = specs.get(key) or specs.get(key.replace('_', '-'))
                if spec is None:
                    f.delete()
                    raise ToolError('%s has no parameter %r; valid: %s'
                                    % (operation, key, ', '.join(sorted(specs))))
                set_config_arg(config, spec, value)
            if opacity is not None:
                f.set_opacity(opacity)
            if blend is not None:
                f.set_blend_mode(blend)
            f.update()
            if merge:
                drawable.merge_filter(f)
                return None
            drawable.append_filter(f)
            return f
        f = self._undoable(ctx, image, do)
        out = {'image_id': image.get_id(), 'drawable_id': drawable.get_id(),
               'operation': operation, 'merged': merge}
        if f is not None:
            out['filter_id'] = f.get_id()
        return out

    def t_add_text_layer(self, args, ctx):
        image = get_image(_opt(args, 'image_id', int))
        text = _require(args, 'text', str)
        size = _opt(args, 'size', float, 32.0)
        if size <= 0:
            raise ToolError('size must be positive')
        if args.get('font'):
            font = Gimp.Font.get_by_name(_check_type(args['font'], str, 'font'))
            if font is None:
                raise ToolError('no font named %r (pdb_call gimp-fonts-get-list to list fonts)'
                                % args['font'])
        else:
            font = Gimp.context_get_font()
        color = parse_color(args['color']) if args.get('color') is not None else None
        x, y = _opt(args, 'x', float, 0.0), _opt(args, 'y', float, 0.0)

        def do():
            layer = Gimp.TextLayer.new(image, text, font, size, Gimp.Unit.pixel())
            if layer is None:
                raise ToolError('could not create text layer')
            image.insert_layer(layer, None, 0)
            layer.set_offsets(int(round(x)), int(round(y)))
            if color is not None:
                layer.set_color(color)
            return layer
        layer = self._undoable(ctx, image, do)
        return item_info(layer)

    def t_scale_image(self, args, ctx):
        image = get_image(_opt(args, 'image_id', int))
        w = _opt(args, 'width', int)
        h = _opt(args, 'height', int)
        if w is None and h is None:
            raise ToolError('give width and/or height')
        W, H = image.get_width(), image.get_height()
        if w is None:
            w = max(1, int(round(W * h / float(H))))
        if h is None:
            h = max(1, int(round(H * w / float(W))))
        interp = args.get('interpolation')
        interp = _enum_member(Gimp.InterpolationType, interp, 'interpolation') if interp else None

        def do():
            Gimp.context_push()
            try:
                if interp is not None:
                    Gimp.context_set_interpolation(interp)
                image.scale(w, h)
            finally:
                Gimp.context_pop()
        self._undoable(ctx, image, do)
        return image_summary(image)

    def t_crop(self, args, ctx):
        image = get_image(_opt(args, 'image_id', int))
        x, y = int(_require(args, 'x', float)), int(_require(args, 'y', float))
        w, h = int(_require(args, 'width', float)), int(_require(args, 'height', float))
        if w < 1 or h < 1 or x < 0 or y < 0 or x + w > image.get_width() or y + h > image.get_height():
            raise ToolError('crop rectangle must lie inside the %dx%d canvas'
                            % (image.get_width(), image.get_height()))
        self._undoable(ctx, image, lambda: image.crop(w, h, x, y))
        return image_summary(image)

    def t_undo(self, args, ctx):
        image = get_image(_opt(args, 'image_id', int))
        if not image.undo_is_enabled():
            raise ToolError('undo is disabled for this image')
        ok = image.undo()
        Gimp.displays_flush()
        if not ok:
            # Core returns FALSE only while an undo group is open; an empty
            # stack is a silent no-op (app/core/gimpimage-undo.c).
            raise ToolError('GAIMP refused to undo right now (an undo group is open)')
        return {'image_id': image.get_id(), 'undone': True}

    def t_redo(self, args, ctx):
        image = get_image(_opt(args, 'image_id', int))
        if not image.undo_is_enabled():
            raise ToolError('undo is disabled for this image')
        ok = image.redo()
        Gimp.displays_flush()
        if not ok:
            # Core returns FALSE only while an undo group is open; an empty
            # stack is a silent no-op (app/core/gimpimage-undo.c).
            raise ToolError('GAIMP refused to redo right now (an undo group is open)')
        return {'image_id': image.get_id(), 'redone': True}

    def t_export_image(self, args, ctx):
        image = get_image(_opt(args, 'image_id', int))
        path = _require(args, 'path', str)
        real = self._check_write(ctx, path, image, _opt(args, 'overwrite', bool, False))
        ok = Gimp.file_save(Gimp.RunMode.NONINTERACTIVE, image, Gio.File.new_for_path(real), None)
        if not ok or not os.path.exists(real):
            err = Gimp.get_pdb().get_last_error() if hasattr(Gimp.get_pdb(), 'get_last_error') else ''
            raise ToolError('export to %s failed%s' % (path, (': ' + err) if err else ''))
        return {'image_id': image.get_id(), 'path': real, 'bytes': os.path.getsize(real)}

    def t_pdb_search(self, args, ctx):
        query = _require(args, 'query', str).strip()
        limit = _opt(args, 'limit', int, 50)
        pdb = Gimp.get_pdb()
        pattern = '(?i)' + re.escape(query) if query else '.*'
        names = list(pdb.query_procedures(pattern, '', '', '', '', '', '', ''))
        by_blurb = list(pdb.query_procedures('', pattern, '', '', '', '', '', ''))
        seen = set()
        ordered = []
        for n in sorted(names) + sorted(by_blurb):
            if n not in seen and not n.startswith(TEMP_PROC_PREFIX):
                seen.add(n)
                ordered.append(n)
        out = []
        for n in ordered[:limit]:
            proc = pdb.lookup_procedure(n)
            out.append({'name': n, 'blurb': proc.get_blurb() if proc else '',
                        'type': _enum_out(proc.get_proc_type()) if proc else None})
        return {'query': query, 'total': len(ordered), 'procedures': out}

    def _lookup(self, name):
        if name.startswith(TEMP_PROC_PREFIX):
            raise ToolError('%s is internal to the bridge' % name)
        proc = Gimp.get_pdb().lookup_procedure(name)
        if proc is None:
            raise ToolError('no procedure named %r (see pdb_search)' % name)
        return proc

    def t_pdb_describe(self, args, ctx):
        name = _require(args, 'name', str)
        proc = self._lookup(name)
        return {
            'name': name,
            'blurb': proc.get_blurb(),
            'help': proc.get_help(),
            'type': _enum_out(proc.get_proc_type()),
            'menu_label': proc.get_menu_label(),
            'arguments': [spec_description(s) for s in proc.get_arguments()],
            'return_values': [spec_description(s) for s in proc.get_return_values()],
            'read_only_safe': pdb_is_query(name, proc),
            'min_level': pdb_required_level(name, proc) or 'never',
        }

    def t_pdb_call(self, args, ctx):
        name = _require(args, 'name', str)
        call_args = _opt(args, 'args', dict, {})
        overwrite = _opt(args, 'overwrite', bool, False)
        proc = self._lookup(name)
        level = ctx['level']
        required = pdb_required_level(name, proc)
        if required is None:
            raise ToolError('permission denied: %s cannot be called through the bridge' % name)
        if LEVEL_RANK[level] < LEVEL_RANK[required]:
            raise ToolError('permission denied: %s needs permission level "%s" (current: "%s"). '
                            'At "edit" only image/layer/selection/path/text/context procedures '
                            'without file arguments are allowed; use the curated tools '
                            '(export_image, open_image) for files.' % (name, required, level))
        is_query = pdb_is_query(name, proc)
        specs = {s.name: s for s in proc.get_arguments()}
        unknown = set(call_args) - set(specs)
        if unknown:
            raise ToolError('%s has no argument(s) %s; valid: %s'
                            % (name, ', '.join(sorted(unknown)), ', '.join(specs)))
        config = proc.create_config()
        image = None
        is_loader = 'load' in name.split('-')
        sidecars = ('.pal',) if name.startswith('file-raw') else ()
        for key, spec in specs.items():
            if key == 'run-mode' and key not in call_args:
                config.set_property(key, Gimp.RunMode.NONINTERACTIVE)
                continue
            if key not in call_args:
                continue
            set_config_arg(config, spec, call_args[key])
            value = config.get_property(key)
            if image is None:
                if isinstance(value, Gimp.Image):
                    image = value
                elif isinstance(value, Gimp.Item):
                    image = value.get_image()
        if name == 'gimp-drawable-filter-new' and level != 'full':
            op = config.get_property('operation-name') if 'operation-name' in specs else None
            if op not in set(Gimp.DrawableFilter.operation_get_available()):
                raise ToolError('permission denied: operation %r is not an available image '
                                'filter (see apply_filter)' % op)
        # Every file and path-like argument is vetted: never into the config
        # folders, and (except for loaders' inputs) under the write rules.
        for key, spec in specs.items():
            if key not in call_args:
                continue
            value = config.get_property(key)
            if isinstance(value, Gio.File):
                path = value.get_path()
                if path is None:
                    raise ToolError('argument %s: only local file paths are supported' % key)
                action = _file_action(spec)
                if action == Gimp.FileChooserAction.OPEN or (
                        is_loader and action != Gimp.FileChooserAction.SAVE):
                    # An input file: it may be read from anywhere except
                    # the configuration folders (the token lives there).
                    self._check_string_arg(key, path)
                    continue
                if action in (Gimp.FileChooserAction.SELECT_FOLDER,
                              Gimp.FileChooserAction.CREATE_FOLDER):
                    real = self._check_folder(ctx, path)
                else:
                    real = self._check_write(ctx, path, image, overwrite, sidecars)
                config.set_property(key, Gio.File.new_for_path(real))
            elif isinstance(value, str):
                self._check_string_arg(key, value)

        def call():
            return proc.run(config)
        if image is not None and not is_query:
            values = self._undoable(ctx, image, call)
        else:
            values = call()
        Gimp.displays_flush()
        status = values.index(0)
        n = values.length()
        if status != Gimp.PDBStatusType.SUCCESS:
            msg = values.index(1) if n > 1 and isinstance(values.index(1), str) else ''
            if not msg:
                msg = Gimp.get_pdb().get_last_error() or ''
            raise ToolError('%s returned %s%s' % (name, _enum_out(status), (': ' + msg) if msg else ''))
        rets = proc.get_return_values()
        out = {}
        for i, spec in enumerate(rets):
            if i + 1 < n:
                out[spec.name] = value_to_json(_return_value(values, i + 1, spec))
        return {'procedure': name, 'status': 'success', 'values': out}

    def t_run_python(self, args, ctx):
        code = _require(args, 'code', str)
        env = {'Gimp': Gimp, 'Gegl': Gegl, 'GLib': GLib, 'Gio': Gio, 'GObject': GObject,
               'result': None, '__name__': '__gaimp_mcp__'}
        buf = io.StringIO()
        try:
            with contextlib.redirect_stdout(buf):
                exec(compile(code, '<run_python>', 'exec'), env)
        except Exception:
            raise ToolError('%s\n%s' % (buf.getvalue(), traceback.format_exc()))
        finally:
            Gimp.displays_flush()
        return {'stdout': buf.getvalue(), 'result': value_to_json(env.get('result'))}
