from xml.etree.ElementTree import Element, ElementTree, fromstring

from enigma import addFont, eLabel, ePixmap, ePoint, eRect, eSize, eWidget, eStack, eRectangle, eWindow, eWindowStyleManager, eWindowStyleSkinned, getDesktop, gFont, getFontFaces, gMainDC, gRGB, BT_ALPHATEST, BT_ALPHABLEND, BT_HALIGN_CENTER, BT_HALIGN_LEFT, BT_HALIGN_RIGHT, BT_KEEP_ASPECT_RATIO, BT_SCALE, BT_VALIGN_BOTTOM, BT_VALIGN_CENTER, BT_VALIGN_TOP
from os.path import basename, dirname, isdir, isfile, join
from os import listdir

from Components.config import ConfigSubsection, ConfigText, config
from Components.Sources.Source import ObsoleteSource
from Components.SystemInfo import SystemInfo, BoxInfo  # noqa: F401  # BoxInfo is imported for use in the include conditional
from Tools.Directories import SCOPE_CONFIG, SCOPE_CURRENT_LCDSKIN, SCOPE_CURRENT_SKIN, SCOPE_FONTS, SCOPE_SKIN, SCOPE_SKIN_IMAGE, resolveFilename, fileReadXML, clearResolveLists  # noqa: F401
from Tools.Import import my_import
from Tools.LoadPixmap import LoadPixmap

DEFAULT_SKIN = SystemInfo["HasFullHDSkinSupport"] and "Simple_Ten_Eighty/skin.xml" or "ViX-Night-HD/skin.xml"
EMERGENCY_SKIN = "skin_default/skin.xml"
EMERGENCY_NAME = "Default OE-A"
DEFAULT_DISPLAY_SKIN = "skin_default/skin_display.xml"
USER_SKIN = "skin_user.xml"
USER_SKIN_TEMPLATE = "skin_user_%s.xml"
SUBTITLE_SKIN = "skin_subtitles.xml"

GUI_SKIN_ID = 0  # Main frame-buffer.
DISPLAY_SKIN_ID = 1  # Front panel / display / LCD.

domScreens = {}  # Dictionary of skin based screens.
colors = {}  # Dictionary of skin color names.
BodyFont = ("Regular", 20, 25, 18)  # font which is used when a font alias definition is missing from the "fonts" dict.
fonts = {}  # Dictionary of predefined and skin defined font aliases.
menus = {}  # Dictionary of images associated with menu entries.
menuicons = {}  # Dictionary of icons associated with menu items.
parameters = {}  # Dictionary of skin parameters used to modify code behavior.
serviceListTemplates = {"styles": {}, "templates": {}}  # Skin defined row templates for the templated service list.
screens = {}  # Dictionary of images associated with screen entries.
setups = {}  # Dictionary of images associated with setup menus.
switchPixmap = {}  # Dictionary of switch images.
scrollbarStyle = None  # When set, a dictionary of scrollbar styles
windowStyles = {}  # Dictionary of window styles for each screen ID.
subtitleFonts = {}  # Dictionary of predefined external text subtitle folnts.
xres = 720
yres = 576


config.skin = ConfigSubsection()
skin = resolveFilename(SCOPE_SKIN, DEFAULT_SKIN)
if not isfile(skin):
	print("[Skin] Error: Default skin '%s' is not readable or is not a file!  Using emergency skin." % skin)
	DEFAULT_SKIN = EMERGENCY_SKIN
config.skin.primary_skin = ConfigText(default=DEFAULT_SKIN)
config.skin.display_skin = ConfigText(default=DEFAULT_DISPLAY_SKIN)

currentPrimarySkin = None
currentDisplaySkin = None
currentLoadingSkin = None
currentScreenName = None
onLoadCallbacks = []

# Skins are loaded in order of priority.  Skin with highest priority is
# loaded last.  This is usually the user-specified skin.  In this way
# any duplicated screens will be replaced by a screen of the same name
# with a higher priority.
#
# GUI skins are saved in the settings file as the path relative to
# SCOPE_SKIN.  The full path is NOT saved.  E.g. "MySkin/skin.xml"
#
# Display skins are saved in the settings file as the path relative to
# SCOPE_CURRENT_LCDSKIN.  The full path is NOT saved.
# E.g. "MySkin/skin_display.xml"
#


def InitSkins(booting=True):
	global currentPrimarySkin, currentDisplaySkin
	global domScreens, colors, BodyFont, fonts, menus, menuicons, parameters, screens, setups, switchPixmap, scrollbarStyle, windowStyles, xres, yres
	# Reset skin dictionaries. We can reload skins without a restart
	# Make sure we keep the original dictionaries as many modules now import skin globals explicitly
	domScreens.clear()
	colors.clear()
	fonts.clear()
	fonts.update({
		"Body": BodyFont
	})
	menus.clear()
	menuicons.clear()
	parameters.clear()
	serviceListTemplates["styles"].clear()
	serviceListTemplates["templates"].clear()
	screens.clear()
	setups.clear()
	switchPixmap.clear()
	scrollbarStyle = None
	windowStyles.clear()
	desktop = getDesktop(GUI_SKIN_ID)
	# Add the emergency skin.  This skin should provide enough functionality
	# to enable basic GUI functions to work.
	if not loadSkin(EMERGENCY_SKIN, scope=SCOPE_CURRENT_SKIN, desktop=desktop, screenID=GUI_SKIN_ID):
		print("[Skin] Error: Adding EMERGENCY_SKIN '%s' has failed!" % EMERGENCY_SKIN)
	# Add the subtitle skin.
	if not loadSkin(SUBTITLE_SKIN, scope=SCOPE_CURRENT_SKIN, desktop=desktop, screenID=GUI_SKIN_ID):
		print("[Skin] Error: Adding SUBTITLE_SKIN '%s' has failed!" % SUBTITLE_SKIN)
	# Add the front panel / display / lcd skin.
	processed = []
	for skin, name in [(config.skin.display_skin.value, "current"), (DEFAULT_DISPLAY_SKIN, "default")]:
		if skin in processed:  # Don't try to add a skin that has already failed.
			continue
		clearResolveLists()
		config.skin.display_skin.value = skin
		if loadSkin(config.skin.display_skin.value, scope=SCOPE_CURRENT_LCDSKIN, desktop=getDesktop(DISPLAY_SKIN_ID), screenID=DISPLAY_SKIN_ID):
			currentDisplaySkin = config.skin.display_skin.value
			break
		print("[Skin] Error: Adding %s display skin '%s' has failed!" % (name, config.skin.display_skin.value))
		processed.append(skin)
	# Add the main GUI skin.
	processed = []
	for skin, name in [(config.skin.primary_skin.value, "current"), (DEFAULT_SKIN, "default")]:
		if skin in processed:  # Don't try to add a skin that has already failed.
			continue
		clearResolveLists()
		config.skin.primary_skin.value = skin
		if loadSkin(config.skin.primary_skin.value, scope=SCOPE_CURRENT_SKIN, desktop=desktop, screenID=GUI_SKIN_ID):
			currentPrimarySkin = config.skin.primary_skin.value
			break
		print("[Skin] Error: Adding %s GUI skin '%s' has failed!" % (name, config.skin.primary_skin.value))
		processed.append(skin)
	# Check for skin related xml additions provided by third parties, such as plugins.
	# Check for these in /etc/enigma2/<SkinName>/*.xml.
	# Files should have clear, unique names like plugin_xyz_skin.xml.
	if isdir(userFolder := join(resolveFilename(SCOPE_CONFIG), dirname(config.skin.primary_skin.value))):
		for file in listdir(userFolder):
			if file.lower().endswith(".xml"):
				loadSkin(join(dirname(config.skin.primary_skin.value), file), scope=SCOPE_CONFIG, desktop=desktop, screenID=GUI_SKIN_ID)
	# Add an optional skin related user skin "skin_user_<SkinName>.xml".  If there is
	# not a skin related user skin then try to add an optional generic user skin.
	loadedUser = False
	if isfile(resolveFilename(SCOPE_SKIN, config.skin.primary_skin.value)):
		name = USER_SKIN_TEMPLATE % dirname(config.skin.primary_skin.value)
		if isfile(resolveFilename(SCOPE_CURRENT_SKIN, name)):
			loadedUser = loadSkin(name, scope=SCOPE_CURRENT_SKIN, desktop=desktop, screenID=GUI_SKIN_ID)
	if not loadedUser:
		loadSkin(USER_SKIN, scope=SCOPE_CURRENT_SKIN, desktop=desktop, screenID=GUI_SKIN_ID)

	# done loading the skin data, set the screen resolution. Once.
	gMainDC.getInstance().setResolution(xres, yres)
	desktop.resize(eSize(xres, yres))

	# notify any other modules about skin reloads
	if not booting:
		def _notifySkinPlugins():
			from Session import SessionObject
			from Components.PluginComponent import plugins
			from Plugins.Plugin import PluginDescriptor
			for plugin in plugins.getPlugins(PluginDescriptor.WHERE_SKINCHANGE):
				plugin(session=SessionObject().session)

		_notifySkinPlugins()
		for method in onLoadCallbacks:
			if method:
				method()

# Temporary entry point for older versions of StartEnigma.py.
#


def loadSkinData(desktop):
	InitSkins()

# Method to load a skin XML file into the skin data structures.
#


def loadSkin(filename, scope=SCOPE_SKIN, desktop=getDesktop(GUI_SKIN_ID), screenID=GUI_SKIN_ID):
	global windowStyles, currentLoadingSkin
	retval = False
	filename = resolveFilename(scope, filename)
	if isfile(filename):
		currentLoadingSkin = filename
		print("[Skin] Loading skin file '%s'." % filename)
		domSkin = fileReadXML(filename)
		if domSkin:
			print("[Skin] DEBUG: Extracting non screen blocks from '%s'.  (scope='%s')" % (filename, {SCOPE_CONFIG: "SCOPE_CONFIG", SCOPE_CURRENT_LCDSKIN: "SCOPE_CURRENT_LCDSKIN", SCOPE_CURRENT_SKIN: "SCOPE_CURRENT_SKIN", SCOPE_FONTS: "SCOPE_FONTS", SCOPE_SKIN: "SCOPE_SKIN", SCOPE_SKIN_IMAGE: "SCOPE_SKIN_IMAGE"}.get(scope, scope)))
			# For loadSingleSkinData colors, bordersets etc. are applied one after
			# the other in order of ascending priority.
			loadSingleSkinData(desktop, screenID, domSkin, filename, scope=scope)
			for element in domSkin:
				if element.tag == "screen":  # Process all screen elements.
					name = element.attrib.get("name", None)
					# "name" attribute is mandatory in <screen> elements
					if name:
						# "id" attribute is optional in <screen> elements, but if present the screen will  only
						# be saved if it matches the current skin type, i.e. GUI_SKIN_ID or DISPLAY_SKIN_ID
						if int(element.attrib.get("id", screenID)) == screenID:
							# print("[Skin] DEBUG: Extracting screen '%s' from '%s'.  (scope='%s')" % (name, filename, scope))
							domScreens[name] = (element, "%s/" % dirname(filename))
				elif element.tag == "windowstyle":  # Process the windowstyle element.
					scrnID = element.attrib.get("id", None)
					# "id" attribute is mandatory in <windowstyle> elements
					if scrnID is not None:
						scrnID = int(scrnID)
						# print("[Skin] DEBUG: Processing a windowstyle ID='%s'." % scrnID)
						domStyle = ElementTree(Element("skin"))
						domStyle.getroot().append(element)
						windowStyles[scrnID] = (desktop, screenID, domStyle.getroot(), filename, scope)
				# Element is not a screen or windowstyle element so no need for it any longer.
			reloadWindowStyles()  # Reload the window style to ensure all skin changes are taken into account.
			print("[Skin] Loading skin file '%s' complete." % filename)
			retval = True
	currentLoadingSkin = None
	return retval


def addOnLoadCallback(callback):
	if callback not in onLoadCallbacks:
		onLoadCallbacks.append(callback)


def removeOnLoadCallback(callback):
	if callback in onLoadCallbacks:
		onLoadCallbacks.remove(callback)


class SkinError(Exception):
	def __init__(self, message):
		self.msg = message

	def __str__(self):
		return "[Skin] {%s}: %s!  Please contact the skin's author!" % (currentLoadingSkin or (currentDisplaySkin if currentScreenName and currentScreenName.lower().endswith("summary") else currentPrimarySkin), self.msg)

# Convert a coordinate string into a number.  Used to convert object position and
# size attributes into a number.
#    s is the input string.
#    e is the the parent object size to do relative calculations on parent
#    size is the size of the object size (e.g. width or height)
#    font is a font object to calculate relative to font sizes
# Note some constructs for speeding up simple cases that are very common.
#
# Can do things like:  10+center-10w+4%
# To center the widget on the parent widget,
#    but move forward 10 pixels and 4% of parent width
#    and 10 character widths backward
# Multiplication, division and subexpressions are also allowed: 3*(e-c/2)
#
# Usage:  center : Center the object on parent based on parent size and object size.
#         e      : Take the parent size/width.
#         c      : Take the center point of parent size/width.
#         %      : Take given percentage of parent size/width.
#         w      : Multiply by current font width. (Only to be used in elements where the font attribute is available, i.e. not "None")
#         h      : Multiply by current font height. (Only to be used in elements where the font attribute is available, i.e. not "None")
#         f      : Replace with getSkinFactor(). Not to be mixed with scaling screens based on screen.resolution attribute.
#


def parseCoordinate(s, e, size=0, font=None, scale=(1, 1)):
	orig = s = s.strip()
	if s.isdigit():  # For speed try a simple number first as these are the most common.
		val = int(s)
	elif s == "center":  # For speed as this can be common case.
		return 0 if not size else (e - size) // 2
	elif s == "e":
		return e
	elif s == "*":
		return None
	else:
		if scale[0] != scale[1]:
			e *= scale[1] / scale[0]
			size *= scale[1] / scale[0]
		if font is None and ("w" in s or "h" in s):
			print("[Skin] Error: 'w' or 'h' is being used in a field where neither is valid. Input string: '%s'" % orig)
			return 0
		# No test on "e" because it's already a variable
		if "center" in s:
			center = (e - size) / 2  # noqa: F841
		if "c" in s:
			c = e / 2  # noqa: F841 do not remove c variable
		if "w" in s:
			s = s.replace("w", "*w")
			w = float(fonts[font][3] * scale[1] / scale[0] if font in fonts else 0)  # noqa: F841
		if "h" in s:
			s = s.replace("h", "*h")
			h = float(fonts[font][2] * scale[1] / scale[0] if font in fonts else 0)  # noqa: F841
		if "%" in s:
			s = s.replace("%", "*e / 100")  # noqa: F841
		if "f" in s:
			f = getSkinFactor() if scale[0] == scale[1] else 1  # noqa: F841, only use getSkinFactor when screen.scale attribute is not present
		# Don't bother trying an int() conversion,
		# because at this point that's almost certainly
		# going to throw an exception.
		try:  # protects against junk in the input
			val = eval(s)
		except Exception as err:
			print("[Skin] %s '%s': Coordinate '%s', processed to '%s', cannot be evaluated!" % (type(err).__name__, err, orig, s))
			val = 0
	# print("[Skin] DEBUG: parseCoordinate s='%s', e='%s', size=%s, font='%s', val='%s', scale='%s'." % (s, e, size, font, val, str(scale)))
	return int(val * scale[0] / scale[1] if scale[0] != scale[1] else val)


def getParentSize(object, desktop):
	if object:
		parent = object.getParent()
		# For some widgets (e.g. ScrollLabel) the skin attributes are applied to a
		# child widget, instead of to the widget itself.  In that case, the parent
		# we have here is not the real parent, but it is the main widget.  We have
		# to go one level higher to get the actual parent.  We can detect this
		# because the 'parent' will not have a size yet.  (The main widget's size
		# will be calculated internally, as soon as the child widget has parsed the
		# skin attributes.)
		if parent and parent.size().isEmpty():
			parent = parent.getParent()
		if parent:
			return parent.size()
		elif desktop:
			return desktop.size()  # Widget has no parent, use desktop size instead for relative coordinates.
	return eSize()


def parseValuePair(s, scale, object=None, desktop=None, size=None):
	x, y = s.split(",")
	parentsize = eSize()
	if object and ("c" in x or "c" in y or "e" in x or "e" in y or "%" in x or "%" in y):  # Need parent size for ce%
		parentsize = getParentSize(object, desktop)
	xval = parseCoordinate(x, parentsize.width(), size and size.width() or 0)
	yval = parseCoordinate(y, parentsize.height(), size and size.height() or 0)
	return (xval * scale[0][0] // scale[0][1], yval * scale[1][0] // scale[1][1])


def parsePosition(s, scale, object=None, desktop=None, size=None):
	return ePoint(*parseValuePair(s, scale, object, desktop, size))


def parseRadius(value):
	data = [x.strip() for x in value.split(";")]
	if len(data) == 2:
		edges = [x.strip() for x in data[1].split(",")]
		edgesMask = {
			"topLeft": eWidget.RADIUS_TOP_LEFT,
			"topRight": eWidget.RADIUS_TOP_RIGHT,
			"top": eWidget.RADIUS_TOP,
			"bottomLeft": eWidget.RADIUS_BOTTOM_LEFT,
			"bottomRight": eWidget.RADIUS_BOTTOM_RIGHT,
			"bottom": eWidget.RADIUS_BOTTOM,
			"left": eWidget.RADIUS_LEFT,
			"right": eWidget.RADIUS_RIGHT,
		}
		edgeValue = 0
		for e in edges:
			edgeValue += edgesMask.get(e, 0)
		return int(data[0]), edgeValue
	else:
		return int(data[0]), eWidget.RADIUS_ALL


def parseSize(s, scale, object=None, desktop=None):
	return eSize(*[max(0, x) for x in parseValuePair(s, scale, object, desktop)])


def parseFont(s, scale=((1, 1), (1, 1))):
	if ";" in s:
		name, size = s.split(";")
		orig = size
		try:
			size = int(size)
		except ValueError:
			try:
				size = size.replace("f", str(getSkinFactor()))
				size = int(eval(size))
			except Exception as err:
				print("[Skin] %s '%s': font size formula '%s', processed to '%s', cannot be evaluated!" % (type(err).__name__, err, orig, s))
				size = None
	else:
		name = s
		size = None
	try:
		f = fonts[name]
		name = f[0]
		size = f[1] if size is None else size
	except KeyError:
		if name not in getFontFaces():
			f = fonts["Body"]
			print("[Skin] Error: Font '%s' (in '%s') is not defined!  Using 'Body' font ('%s') instead." % (name, s, f[0]))
			name = f[0]
			size = f[1] if size is None else size
	return gFont(name, int(size) * scale[0][0] // scale[0][1])


def parseColor(value, default=0x00FFFFFF):
	if value[0] == "#":
		try:
			value = gRGB(int(value[1:], 0x10))
		except ValueError:
			value = gRGB(default)
	elif value in colors:
		value = colors[value]
	else:
		value = gRGB(default)
	return value


def parseGradient(value):
	def validColor(value):
		return (value.startswith("#") and len(value) in (9, 7)) or value in colors

	data = [x.strip() for x in value.split(",")]
	gradientColors = [gRGB(0x00000000), gRGB(0x00FFFFFF), gRGB(0x00FFFFFF)]  # Start color, center color, end color.
	colorCount = 0
	for color in data[:3]:
		if not validColor(color):
			break
		gradientColors[colorCount] = parseColor(color)
		colorCount += 1
	if colorCount == 2:  # Two colors means start and end, drawRectangle treats center == end as a two color gradient.
		gradientColors[2] = gradientColors[1]
	argCount = len(data) - colorCount
	if colorCount > 1 and argCount:
		options = {
			"horizontal": eWidget.GRADIENT_HORIZONTAL,
			"vertical": eWidget.GRADIENT_VERTICAL,
		}
		direction = parseOptions(options, "gradient", data[colorCount], eWidget.GRADIENT_VERTICAL)
		alphaBlend = int(argCount > 1 and parseBoolean("alphablend", data[colorCount + 1]))
	else:
		direction = eWidget.GRADIENT_VERTICAL
		alphaBlend = 0
	return (gradientColors[0], gradientColors[1], gradientColors[2], direction, alphaBlend)


def parseOptions(options, attribute, value, default):
	if options and isinstance(options, dict):
		if value in options.keys():
			value = options[value]
		else:
			value = default
	else:
		value = default
	return value


def parseBoolean(attribute, value):
	return value.lower() in ("1", attribute, "enabled", "on", "true", "yes")


def parseCarouselFocus(value):  # The carousel slot (counted from 0) that holds the selection, "center" for the middle one (-1).
	return -1 if value.lower() in ("center", "centre", "middle") else int(value)


def parseParameter(s):
	"""This function is responsible for parsing parameters in the skin, it can parse integers, floats, hex colors, hex integers, named colors, fonts and strings."""
	if s[0] == "*":  # String.
		return s[1:]
	elif s[0] == "#":  # HEX Color.
		return int(s[1:], 16)
	elif s[:2] == "0x":  # HEX Integer.
		return int(s, 16)
	elif "." in s:  # Float number.
		return float(s)
	elif s in colors:  # Named color.
		return colors[s].argb()
	elif s.find(";") != -1:  # Font.
		font, size = [x.strip() for x in s.split(";", 1)]
		return [font, parseScale(size)]
	else:  # Integer.
		return parseScale(s)


def parseScale(s):
	# Replaces "f" with skin factor in non-coordinte fields and evaluates the formula
	try:
		val = int(s)
	except ValueError:
		f = getSkinFactor()  # noqa: F841
		try:
			val = int(eval(s))
		except Exception as err:
			print("[Skin] parseScale: %s '%s': formula '%s' cannot be evaluated!" % (type(err).__name__, err, s))
			val = 0
	return val


def parseServiceListTemplates(tag, scope, pathSkin):
	"""Parse a <servicelisttemplates> element into dictionaries understood by eListboxServiceTemplateContent.

	Styles are colour sets, templates describe the rows (and the items in a row) of a service list entry.
	A template can inherit from an earlier one with base="name"; its own rows with an id replace the
	inherited row with the same id, all others are appended."""
	scale = ((1, 1), (1, 1))
	styles = serviceListTemplates["styles"]
	templates = serviceListTemplates["templates"]
	colorKeys = ("fg", "fgSelected", "fgFallback", "fgSelectedFallback", "fgNotAvail", "fgRecorded", "fgMarked", "fgMarkedSelected", "border", "borderSelected")
	fontGroups = {"name": 0, "number": 1, "info": 2, "next": 3, "remaining": 4, "custom1": 5, "custom2": 6, "custom3": 7}

	def number(node, key, default=0):
		value = node.attrib.get(key)
		return parseScale(value) if value not in (None, "") else default

	def parseItem(node):
		a = node.attrib
		itemType = a.get("type", "text")
		item = {"type": itemType, "id": a.get("id", ""), "visible": a.get("visible", "")}
		text = a.get("text")
		if text is None:
			text = "{number}" if itemType == "number" else "{name}" if itemType == "text" else ""
		item["text"] = text
		width = a.get("width", "auto").strip()
		if width == "auto":
			item["wmode"] = 1
		elif width.startswith("*"):
			item["wmode"] = 2
			item["weight"] = int(width[1:] or 1)
		elif width.startswith("@"):  # width taken from a runtime parameter, e.g. the column width
			item["wmode"] = 3
			item["param"] = width[1:]
		else:
			item["wmode"] = 0
			item["width"] = parseScale(width)
		for key in ("height", "margin", "min", "border", "lineHeight"):
			if key in a:
				item[key] = parseScale(a[key])
		if "weight" in a:
			item["weight"] = int(a["weight"])
		if "align" in a:
			item["align"] = a["align"]
		if "valign" in a:
			item["valign"] = a["valign"]
		# members of a <stack>: alignment along the stack, alignment across it, take the remaining space
		for key in ("stackAlign", "stackCross"):
			if key in a:
				item[key] = a[key].lower()
		if "stackFill" in a:
			item["stackFill"] = parseBoolean("stackFill", a["stackFill"])
		if "pos" in a:
			pos = [parseScale(x.strip()) for x in a["pos"].split(",")]
			if len(pos) == 4:
				item["pos"] = pos
		if "font" in a:
			font = parseFont(a["font"], scale)
			item["font"] = font.family
			item["fontSize"] = font.pointSize
		if "fontGroup" in a:
			item["fontGroup"] = fontGroups.get(a["fontGroup"], 0)
		if "style" in a:
			item["style"] = a["style"]
		# rect: own colours, border and rounded corners ("8" or "8;top,left" like itemCornerRadius); any item: draw order
		for key in ("color", "colorSelected", "borderColor", "borderColorSelected"):
			if key in a:
				item[key] = parseColor(a[key]).argb()
		if "radius" in a:
			item["radius"], item["edges"] = parseRadius(a["radius"])
		if "z" in a:
			item["z"] = int(a["z"])
		# pixmap: static images from the skin
		for key in ("src", "srcSelected"):
			if key in a:
				resolved = resolveFilename(scope, a[key], path_prefix=pathSkin)
				if isfile(resolved):
					item[key] = resolved
				else:
					print("[Skin] servicelisttemplates: pixmap '%s' (%s) not found!" % (a[key], resolved))
		for key in ("ellipsis", "reserve", "keepAspect"):
			if key in a:
				item[key] = parseBoolean(key, a[key])
		return item

	def parseRow(node):
		a = node.attrib
		row = {"id": a.get("id", ""), "for": a.get("for", "service"), "visible": a.get("visible", ""), "items": [], "stacks": []}
		# <item> and <stack> in document order; the items of a <stack> are kept in the row's item list, tagged with the stack
		for child in node:
			if child.tag == "item":
				row["items"].append(parseItem(child))
			elif child.tag == "stack":
				stack = {"layout": child.attrib.get("layout", "horizontal"), "spacing": number(child, "spacing"), "visible": child.attrib.get("visible", "")}
				if "pos" in child.attrib:
					pos = [parseScale(x.strip()) for x in child.attrib["pos"].split(",")]
					if len(pos) == 4:
						stack["pos"] = pos
				stackId = len(row["stacks"])
				row["stacks"].append(stack)
				for sub in child.findall("item"):
					item = parseItem(sub)
					item["stack"] = stackId
					row["items"].append(item)
		if "height" in a:
			row["height"] = parseScale(a["height"])
		if "weight" in a:
			row["weight"] = int(a["weight"])
		if "align" in a:
			row["align"] = a["align"]
		row["gap"] = number(node, "gap")
		padding = [parseScale(x.strip()) for x in a.get("padding", "0").split(",")]
		# padding="left,right" (one value: both sides) or padding="left,right,top,bottom"
		row["padLeft"] = padding[0]
		row["padRight"] = padding[1] if len(padding) > 1 else padding[0]
		row["padTop"] = padding[2] if len(padding) > 2 else 0
		row["padBottom"] = padding[3] if len(padding) > 3 else 0
		return row

	for style in tag.findall("styles/style"):
		name = style.attrib.get("name")
		if not name:
			raise SkinError("Tag 'style' in 'servicelisttemplates' needs a name")
		entry = {"name": name}
		for key in colorKeys:
			if key in style.attrib:
				entry[key] = parseColor(style.attrib[key]).argb()
		styles[name] = entry

	for template in tag.findall("template"):
		a = template.attrib
		name = a.get("name")
		if not name:
			raise SkinError("Tag 'template' in 'servicelisttemplates' needs a name")
		base = templates.get(a.get("base", ""))
		entry = {"name": name, "title": a.get("title", name), "rows": []}
		if base:
			# "large" is derived from the own row count, so it is not inherited
			entry.update({k: v for k, v in base.items() if k not in ("name", "title", "rows", "large")})
			entry["rows"] = list(base["rows"])
		# layout: "list" (vertical, default), "horizontal" or "grid"; the cell size is itemWidth x itemHeight
		# spanMarkers="1": in a grid a marker takes a row of its own, as wide as the whole grid
		for key in ("layout", "large", "spanMarkers"):
			if key in a:
				entry[key] = a[key]
		for key in ("itemHeight", "itemWidth", "markerHeight"):
			if key in a:
				entry[key] = parseScale(a[key])
		# listbox settings of the template, they replace the ones of the widget; what is not given is taken from the widget
		for key in ("selectionZoom", "carouselZoom", "carouselCenterWidth", "carouselCenterHeight"):
			if key in a:
				entry[key] = parseScale(a[key]) if key.startswith("carouselCenter") else int(a[key])
		if "carousel" in a:
			entry["carousel"] = parseBoolean("carousel", a["carousel"])
		if "carouselFocus" in a:
			entry["carouselFocus"] = parseCarouselFocus(a["carouselFocus"])
		# itemSpacing="x,y" (or one value for both): the gap between the tiles
		if "itemSpacing" in a:
			entry["spacingX"], entry["spacingY"] = parseSpacing(a["itemSpacing"])
		# ...or each direction alone, itemSpacingX between the columns, itemSpacingY between the rows
		if "itemSpacingX" in a:
			entry["spacingX"] = parseScale(a["itemSpacingX"])
		if "itemSpacingY" in a:
			entry["spacingY"] = parseScale(a["itemSpacingY"])
		for rowNode in template.findall("row"):
			row = parseRow(rowNode)
			for index, old in enumerate(entry["rows"]):
				if row["id"] and old["id"] == row["id"]:
					entry["rows"][index] = row
					break
			else:
				entry["rows"].append(row)
		serviceRows = len([x for x in entry["rows"] if x["for"] == "service"])
		large = entry.get("large")
		entry["large"] = (1 if serviceRows > 1 else 0) if large is None else parseBoolean("large", str(large))
		# no itemHeight in the template: the itemHeight of the widget is used
		templates[name] = entry


def parseSpacing(s):
	# "10" (both directions) or "10,20" (horizontal, vertical): the gap between the tiles of a listbox
	parts = [parseScale(x.strip()) for x in str(s).split(",")]
	return (parts[0], parts[0]) if len(parts) == 1 else (parts[0], parts[1])


def mergeScale(s1, s2):
	#  merge ((w, w), (h, h)) with ((x, x), (y, y))
	return ((s1[0][0] * s2[0][0], s1[0][1] * s2[0][1]), (s1[1][0] * s2[1][0], s1[1][1] * s2[1][1]))


def parseScrollbarMode(s):
	from enigma import eListbox
	try:
		return {
			"showOnDemand": eListbox.showOnDemand,
			"showAlways": eListbox.showAlways,
			"showNever": eListbox.showNever,
			"showLeft": eListbox.showLeft,
			"showTop": eListbox.showTop,
		}[s]
	except KeyError:
		print("[Skin] Error: Invalid scrollbarMode '%s'!  Must be one of 'showOnDemand', 'showAlways', 'showNever' or 'showLeft'." % s)


def loadPixmap(path, desktop, width=0, height=0):
	option = path.find("#")
	if option != -1:
		path = path[:option]
	if not SystemInfo["rc_default"] and basename(path) == "rc.png":
		path = SystemInfo["RCImage"]
	pixmap = LoadPixmap(path, desktop, None, width, height)
	if pixmap is None:
		raise SkinError("Pixmap file '%s' not found" % path)
	return pixmap


def collectAttributes(skinAttributes, node, context, skinPath=None, ignore=(), filenames=frozenset(("pixmap", "pointer", "seek_pointer", "backgroundPixmap", "selectionPixmap", "selectionPixmapLarge", "sliderPixmap", "scrollbarSliderPicture", "scrollbarbackgroundPixmap", "scrollbarBackgroundPicture"))):
	size = None
	pos = None
	font = None
	for attrib, value in node.items():  # Walk all attributes.
		if attrib not in ignore:
			if attrib in filenames:
				# DEBUG: Why does a SCOPE_CURRENT_LCDSKIN image replace the GUI image?!?!?!
				pngfile = resolveFilename(SCOPE_CURRENT_SKIN, value, path_prefix=skinPath)
				if not isfile(pngfile) and isfile(resolved := resolveFilename(SCOPE_CURRENT_LCDSKIN, value, path_prefix=skinPath)):
					pngfile = resolved
				value = pngfile
			# Bit of a hack this, really.  When a window has a flag (e.g. wfNoBorder)
			# it needs to be set at least before the size is set, in order for the
			# window dimensions to be calculated correctly in all situations.
			# If wfNoBorder is applied after the size has been set, the window will
			# fail to clear the title area.  Similar situation for a scrollbar in a
			# listbox; when the scrollbar setting is applied after the size, a scrollbar
			# will not be shown until the selection moves for the first time.
			if attrib == "size":
				size = value
			elif attrib == "position":
				pos = value
			elif attrib == "font":
				font = value
				skinAttributes.append((attrib, font))
			else:
				skinAttributes.append((attrib, value))
	if pos is not None:
		pos, size = context.parse(pos, size, font)
		skinAttributes.append(("position", pos))
	if size is not None:
		skinAttributes.append(("size", size))


class AttributeParser:
	def __init__(self, guiObject, desktop, scale=((1, 1), (1, 1))):
		self.guiObject = guiObject
		self.desktop = desktop
		self.scaleTuple = scale

	def applyOne(self, attrib, value):
		try:
			getattr(self, attrib)(value)
		except AttributeError:
			print("[Skin] Attribute '%s' (with value of '%s') in object of type '%s' is not implemented!" % (attrib, value, self.guiObject.__class__.__name__))
		except SkinError as err:
			print("[Skin] Error: %s" % str(err))
		except Exception:
			print("[Skin] Attribute '%s' with wrong (or unknown) value '%s' in object of type '%s'!" % (attrib, value, self.guiObject.__class__.__name__))

	def applyAll(self, attrs):
		attrs.sort(key=lambda a: {"pixmap": 1, "scale": -1}.get(a[0], 0))  # For svg pixmap scale required the size, so sort pixmap last (and scale first)

		# if skin attribute "screen.resolution" is set, graphics should be scaled, so force that here
		if attrs and attrs[-1][0] == "pixmap" and (self.scaleTuple[0][0] != self.scaleTuple[0][1] or self.scaleTuple[1][0] != self.scaleTuple[1][1]) and attrs[0][0] != "scale":
			attrs.insert(0, ("scale", "1"))

		for attrib, value in attrs:
			self.applyOne(attrib, value)

	def applyHorizontalScale(self, value):
		return int(value) if self.scaleTuple[0][0] == self.scaleTuple[0][1] else int(int(value) * self.scaleTuple[0][0] / self.scaleTuple[0][1])

	def applyVerticalScale(self, value):
		return int(value) if self.scaleTuple[1][0] == self.scaleTuple[1][1] else int(int(value) * self.scaleTuple[1][0] / self.scaleTuple[1][1])

	def alphaBlend(self, value):
		self.guiObject.setWidgetAlphaBlend(parseBoolean("alphablend", value))

	def conditional(self, value):
		pass

	def connection(self, value):
		pass

	def objectTypes(self, value):
		pass

	def objectTypesInverted(self, value):
		pass

	def position(self, value):
		self.guiObject.move(ePoint(*value) if isinstance(value, tuple) else parsePosition(value, self.scaleTuple, self.guiObject, self.desktop, self.guiObject.csize()))

	def size(self, value):
		self.guiObject.resize(eSize(*value) if isinstance(value, tuple) else parseSize(value, self.scaleTuple, self.guiObject, self.desktop))

	def align(self, value):
		self.guiObject.setAlign(value)

	def spacing(self, value):
		self.guiObject.setSpacing(int(value))

	def stack(self, value):  # This is a dummy method for the parser.
		pass

	def stackCross(self, value):  # Alignment across the stack direction: top/left, center, bottom/right.
		crossAlign = {"top": 1, "left": 1, "center": 2, "bottom": 3, "right": 3}
		if value.lower() not in crossAlign:
			raise SkinError("Invalid stackCross value '%s', use top, left, center, bottom or right" % value)
		self.guiObject.setStackCross(crossAlign[value.lower()])

	def stackFill(self, value):
		self.guiObject.setStackFill(int(parseBoolean("stackFill", value)))

	def animationPaused(self, value):
		pass

	def animationMode(self, value):
		try:
			self.guiObject.setAnimationMode({
				"disable": 0x00,
				"off": 0x00,
				"offshow": 0x10,
				"offhide": 0x01,
				"onshow": 0x01,
				"onhide": 0x10,
				"disable_onshow": 0x10,
				"disable_onhide": 0x01
			}[value])
		except KeyError:
			print("[Skin] Error: Invalid animationMode '%s'!  Must be one of 'disable', 'off', 'offshow', 'offhide', 'onshow' or 'onhide'." % value)

	def title(self, value):
		self.guiObject.setTitle(value and _(value))

	def text(self, value):
		self.guiObject.setText(value and _(value))

	def font(self, value):
		self.guiObject.setFont(parseFont(value, self.scaleTuple))

	def secondfont(self, value):
		self.guiObject.setSecondFont(parseFont(value, self.scaleTuple))

	def widgetBorderColor(self, value):
		self.guiObject.setWidgetBorderColor(parseColor(value))

	def widgetBorderWidth(self, value):
		self.guiObject.setWidgetBorderWidth(self.applyVerticalScale(parseScale(value)))

	def zPosition(self, value):
		self.guiObject.setZPosition(int(value))

	def itemHeight(self, value):
		self.guiObject.setItemHeight(self.applyVerticalScale(parseScale(value)))

	def itemWidth(self, value):
		self.guiObject.setItemWidth(self.applyHorizontalScale(parseScale(value)))

	def itemSpacing(self, value):  # Gap between the tiles of a listbox: "10" for both directions or "10,20" (horizontal, vertical).
		try:
			x, y = parseSpacing(value)
		except Exception:
			print("[Skin] Error: Invalid itemSpacing '%s'!  Must be a pixel value such as '10' or '10,20'." % value)
			return
		self.guiObject.setItemSpacing(self.applyHorizontalScale(x), self.applyVerticalScale(y))

	def itemSpacingX(self, value):  # Gap between the columns of a grid (the tiles of a horizontal list).
		self.guiObject.setItemSpacingX(self.applyHorizontalScale(parseScale(value)))

	def itemSpacingY(self, value):  # Gap between the rows of a grid (the tiles of a vertical list).
		self.guiObject.setItemSpacingY(self.applyVerticalScale(parseScale(value)))

	def itemCornerRadius(self, value):
		radius, edgeValue = parseRadius(value)
		self.guiObject.setItemCornerRadius(radius, edgeValue)

	def itemCornerRadiusSelected(self, value):
		radius, edgeValue = parseRadius(value)
		self.guiObject.setItemCornerRadiusSelected(radius, edgeValue)

	def itemGradient(self, value):
		self.guiObject.setItemGradient(*parseGradient(value))

	def itemGradientSelected(self, value):
		self.guiObject.setItemGradientSelected(*parseGradient(value))

	def pixmap(self, value):
		if value.endswith(".svg"):  # if grafic is svg force alphatest to "blend"
			self.guiObject.setAlphatest(BT_ALPHABLEND)
		self.guiObject.setPixmap(loadPixmap(value, self.desktop, self.guiObject.size().width(), self.guiObject.size().height()))

	def backgroundPixmap(self, value):
		self.guiObject.setBackgroundPicture(loadPixmap(value, self.desktop))

	def selectionPixmap(self, value):
		self.guiObject.setSelectionPicture(loadPixmap(value, self.desktop))

	def selectionPixmapLarge(self, value):
		self.guiObject.setSelectionPictureLarge(loadPixmap(value, self.desktop))

	def sliderPixmap(self, value):
		self.guiObject.setScrollbarPixmap(loadPixmap(value, self.desktop))

	def scrollbarbackgroundPixmap(self, value):
		self.guiObject.setScrollbarBackgroundPixmap(loadPixmap(value, self.desktop))

	def scrollbarSliderPicture(self, value):  # For compatibility same as sliderPixmap.
		self.sliderPixmap(value)

	def scrollbarBackgroundPicture(self, value):  # For compatibility same as scrollbarbackgroundPixmap.
		self.scrollbarbackgroundPixmap(value)

	def alphatest(self, value):
		try:
			self.guiObject.setAlphatest({
				"on": BT_ALPHATEST,
				"off": 0,
				"blend": BT_ALPHABLEND
			}[value])
		except KeyError:
			print("[Skin] Error: Invalid alphatest '%s'!  Must be one of 'on', 'off' or 'blend'." % value)

	def scale(self, value):
		self.guiObject.setScale(int(parseBoolean("scale", value)))

	def scaleFlags(self, value):
		base = BT_SCALE | BT_KEEP_ASPECT_RATIO
		try:
			self.guiObject.setPixmapScaleFlags({
				"none": 0,
				"scale": BT_SCALE,
				"scaleKeepAspect": base,
				"scaleLeftTop": base | BT_HALIGN_LEFT | BT_VALIGN_TOP,
				"scaleLeftCenter": base | BT_HALIGN_LEFT | BT_VALIGN_CENTER,
				"scaleLeftBottom": base | BT_HALIGN_LEFT | BT_VALIGN_BOTTOM,
				"scaleCenterTop": base | BT_HALIGN_CENTER | BT_VALIGN_TOP,
				"scaleCenter": base | BT_HALIGN_CENTER | BT_VALIGN_CENTER,
				"scaleCenterBottom": base | BT_HALIGN_CENTER | BT_VALIGN_BOTTOM,
				"scaleRightTop": base | BT_HALIGN_RIGHT | BT_VALIGN_TOP,
				"scaleRightCenter": base | BT_HALIGN_RIGHT | BT_VALIGN_CENTER,
				"scaleRightBottom": base | BT_HALIGN_RIGHT | BT_VALIGN_BOTTOM,
				"moveLeftTop": BT_HALIGN_LEFT | BT_VALIGN_TOP,
				"moveLeftCenter": BT_HALIGN_LEFT | BT_VALIGN_CENTER,
				"moveLeftBottom": BT_HALIGN_LEFT | BT_VALIGN_BOTTOM,
				"moveCenterTop": BT_HALIGN_CENTER | BT_VALIGN_TOP,
				"moveCenter": BT_HALIGN_CENTER | BT_VALIGN_CENTER,
				"moveCenterBottom": BT_HALIGN_CENTER | BT_VALIGN_BOTTOM,
				"moveRightTop": BT_HALIGN_RIGHT | BT_VALIGN_TOP,
				"moveRightCenter": BT_HALIGN_RIGHT | BT_VALIGN_CENTER,
				"moveRightBottom": BT_HALIGN_RIGHT | BT_VALIGN_BOTTOM
			}[value])
		except KeyError:
			print("[Skin] Error: Invalid scale '%s'!  Must be one of 'none', 'scale', 'scaleKeepAspect', 'scaleLeftTop', 'scaleLeftCenter', 'scaleLeftBotton', 'scaleCenterTop', 'scaleCenter', 'scaleCenterBotton', 'scaleRightTop', 'scaleRightCenter', 'scaleRightBottom', 'moveLeftTop', 'moveLeftCenter', 'moveLeftBotton', 'moveCenterTop', 'moveCenter', 'moveCenterBottom', 'moveRightTop', 'moveRightCenter', 'moveRightBottom' ('Center'/'Centre'/'Middle' are equivalent)." % value)

	def listOrientation(self, value):  # Used by eListbox.
		try:
			self.guiObject.setOrientation({
				"orVertical": self.guiObject.orVertical,
				"vertical": self.guiObject.orVertical,  # compatibility with openatv
				"orHorizontal": self.guiObject.orHorizontal,
				"horizontal": self.guiObject.orHorizontal,  # compatibility with openatv
				"orGrid": self.guiObject.orGrid,
				"grid": self.guiObject.orGrid,  # compatibility with openatv
			}[value])
		except:
			print("[Skin] Error: Invalid listOrientation '%s'!  Must be one of 'orVertical', 'vertical', 'orHorizontal', 'horizontal', 'orGrid' or 'grid'." % value)

	def orientation(self, value):  # Used by eSlider.
		try:
			self.guiObject.setOrientation(*{
				"orVertical": (self.guiObject.orVertical, False),
				"orTopToBottom": (self.guiObject.orVertical, False),
				"orBottomToTop": (self.guiObject.orVertical, True),
				"orHorizontal": (self.guiObject.orHorizontal, False),
				"orLeftToRight": (self.guiObject.orHorizontal, False),
				"orRightToLeft": (self.guiObject.orHorizontal, True),
				"orCircular": (self.guiObject.orCircular, False),
				"orClockwise": (self.guiObject.orCircular, False),
				"orCounterClockwise": (self.guiObject.orCircular, True)
			}[value])
		except KeyError:
			print("[Skin] Error: Invalid orientation '%s'!  Must be one of 'orVertical', 'orTopToBottom', 'orBottomToTop', 'orHorizontal', 'orLeftToRight', 'orRightToLeft', 'orCircular', 'orClockwise' or 'orCounterClockwise'." % value)

	def valign(self, value):
		try:
			self.guiObject.setVAlign({
				"top": self.guiObject.alignTop,
				"center": self.guiObject.alignCenter,
				"bottom": self.guiObject.alignBottom
			}[value])
		except KeyError:
			print("[Skin] Error: Invalid valign '%s'!  Must be one of 'top', 'center' or 'bottom'." % value)

	def halign(self, value):
		try:
			self.guiObject.setHAlign({
				"left": self.guiObject.alignLeft,
				"center": self.guiObject.alignCenter,
				"right": self.guiObject.alignRight,
				"block": self.guiObject.alignBlock
			}[value])
		except KeyError:
			print("[Skin] Error: Invalid halign '%s'!  Must be one of 'left', 'center', 'right' or 'block'." % value)

	def textOffset(self, value):
		x, y = value.split(",")
		self.guiObject.setTextOffset(ePoint(int(x) * self.scaleTuple[0][0] // self.scaleTuple[0][1], int(y) * self.scaleTuple[1][0] // self.scaleTuple[1][1]))

	# Style of header entries of a listbox (ListHeader entries, the config HEADER element): non selectable section
	# titles. Everything that is not given falls back to the normal item style.
	def headerFont(self, value):
		self.guiObject.setHeaderFont(parseFont(value, self.scaleTuple))

	def headerForegroundColor(self, value):
		self.guiObject.setHeaderForegroundColor(parseColor(value))

	def headerBackgroundColor(self, value):
		self.guiObject.setHeaderBackgroundColor(parseColor(value))

	def headerLineColor(self, value):
		self.guiObject.setHeaderLineColor(parseColor(value))

	def headerLineThickness(self, value):
		self.guiObject.setHeaderLineThickness(self.applyVerticalScale(parseScale(value)))

	def headerLineStyle(self, value):  # "bottom" (default), "top", "split" (line on both sides of the title, like a service list marker) or "none"
		try:
			self.guiObject.setHeaderLineStyle({
				"bottom": self.guiObject.headerLineBottom,
				"top": self.guiObject.headerLineTop,
				"split": self.guiObject.headerLineSplit,
				"none": self.guiObject.headerLineNone
			}[value])
		except KeyError:
			print("[Skin] Error: Invalid headerLineStyle '%s'!  Must be one of 'bottom', 'top', 'split' or 'none'." % value)

	def headerLineMargin(self, value):  # Gap between the title and the line(s) of a "split" header.
		self.guiObject.setHeaderLineMargin(self.applyHorizontalScale(parseScale(value)))

	def headerHeight(self, value):  # Height of a header row, a vertical listbox lays out its rows with it.
		self.guiObject.setHeaderHeight(self.applyVerticalScale(parseScale(value)))

	def headerValign(self, value):
		try:
			self.guiObject.setHeaderVAlign({
				"top": self.guiObject.alignTop,
				"center": self.guiObject.alignCenter,
				"bottom": self.guiObject.alignBottom
			}[value])
		except KeyError:
			print("[Skin] Error: Invalid headerValign '%s'!  Must be one of 'top', 'center' or 'bottom'." % value)

	def headerHalign(self, value):
		try:
			self.guiObject.setHeaderHAlign({
				"left": self.guiObject.alignLeft,
				"center": self.guiObject.alignCenter,
				"right": self.guiObject.alignRight,
				"block": self.guiObject.alignBlock
			}[value])
		except KeyError:
			print("[Skin] Error: Invalid headerHalign '%s'!  Must be one of 'left', 'center', 'right' or 'block'." % value)

	def headerTextOffset(self, value):
		x, y = value.split(",")
		self.guiObject.setHeaderTextOffset(ePoint(int(x) * self.scaleTuple[0][0] // self.scaleTuple[0][1], int(y) * self.scaleTuple[1][0] // self.scaleTuple[1][1]))

	def flags(self, value):
		flags = value.split(",")
		for f in flags:
			try:
				fv = eWindow.__dict__[f]
				self.guiObject.setFlag(fv)
			except KeyError:
				print("[Skin] Error: Invalid flag '%s'!" % f)

	def backgroundColor(self, value):
		if "," in value:
			self.guiObject.setBackgroundGradient(*parseGradient(value))
		else:
			self.guiObject.setBackgroundColor(parseColor(value, 0x00000000))

	def backgroundColorSelected(self, value):
		if "," in value:
			self.guiObject.setBackgroundGradientSelected(*parseGradient(value))
		else:
			self.guiObject.setBackgroundColorSelected(parseColor(value, 0x00000000))

	def backgroundGradient(self, value):
		self.guiObject.setBackgroundGradient(*parseGradient(value))

	def backgroundGradientSelected(self, value):
		self.guiObject.setBackgroundGradientSelected(*parseGradient(value))

	def foregroundColor(self, value):
		if "," in value:
			self.guiObject.setForegroundGradient(*parseGradient(value))  # Only for eSlider.
		else:
			self.guiObject.setForegroundColor(parseColor(value, 0x00FFFFFF))

	def foregroundColorSelected(self, value):
		self.guiObject.setForegroundColorSelected(parseColor(value))

	def foregroundNotCrypted(self, value):
		self.guiObject.setForegroundColor(parseColor(value))

	def backgroundNotCrypted(self, value):
		self.guiObject.setBackgroundColor(parseColor(value))

	def foregroundCrypted(self, value):
		self.guiObject.setForegroundColor(parseColor(value))

	def backgroundCrypted(self, value):
		self.guiObject.setBackgroundColor(parseColor(value))

	def foregroundEncrypted(self, value):
		self.guiObject.setForegroundColor(parseColor(value))

	def backgroundEncrypted(self, value):
		self.guiObject.setBackgroundColor(parseColor(value))

	def shadowColor(self, value):
		self.guiObject.setShadowColor(parseColor(value))

	def selectionDisabled(self, value):
		self.guiObject.setSelectionEnable(int(not parseBoolean("selectiondisabled", value)))

	def transparent(self, value):
		self.guiObject.setTransparent(int(parseBoolean("transparent", value)))

	def borderColor(self, value):
		self.guiObject.setBorderColor(parseColor(value))

	def ringWidth(self, value):  # Used by eSlider.
		self.guiObject.setRingWidth(self.applyVerticalScale(parseScale(value)))

	def ringStart(self, value):  # Used by eSlider.
		self.guiObject.setRingStart(int(value))

	def borderWidth(self, value):
		self.guiObject.setBorderWidth(self.applyVerticalScale(parseScale(value)))

	def cornerRadius(self, value):
		radius, edgeValue = parseRadius(value)
		self.guiObject.setCornerRadius(radius, edgeValue)

	def scrollbarSliderBorderWidth(self, value):
		self.guiObject.setScrollbarBorderWidth(self.applyHorizontalScale(parseScale(value)))

	def scrollbarWidth(self, value):
		self.guiObject.setScrollbarWidth(self.applyHorizontalScale(parseScale(value)))

	def scrollbarSliderBorderColor(self, value):
		self.guiObject.setScrollbarBorderColor(parseColor(value))

	def scrollbarSliderForegroundColor(self, value):
		self.guiObject.setScrollbarForegroundColor(parseColor(value))

	def scrollbarMode(self, value):
		self.guiObject.setScrollbarMode(parseScrollbarMode(value))

	def enableWrapAround(self, value):
		self.guiObject.setWrapAround(parseBoolean("enablewraparound", value))

	def carousel(self, value):  # Selection stays on the centre slot, entries scroll past it (horizontal/vertical listboxes).
		self.guiObject.setCarousel(parseBoolean("carousel", value))

	def selectionZoom(self, value):  # Selected entry size in percent for horizontal and grid listboxes, 100 = off (default).
		try:
			self.guiObject.setSelectionZoom(int(value))
		except ValueError:
			print("[Skin] Error: Invalid selectionZoom '%s'!  Must be a percentage such as '110'." % value)

	def scrollType(self, value):  # "page" (default): jump to the page holding the selection; "item": scroll only as far as needed.
		try:
			self.guiObject.setScrollType({
				"page": self.guiObject.scrollByPage,
				"item": self.guiObject.scrollByItem
			}[value])
		except KeyError:
			print("[Skin] Error: Invalid scrollType '%s'!  Must be one of 'page' or 'item'." % value)

	def carouselZoom(self, value):  # Centre slot size in percent, 100 = no zoom (default 112).
		try:
			self.guiObject.setCarouselZoom(int(value))
		except ValueError:
			print("[Skin] Error: Invalid carouselZoom '%s'!  Must be a percentage such as '112'." % value)

	def carouselCenterWidth(self, value):  # Width of the focused carousel tile, if it differs from itemWidth.
		self.guiObject.setCarouselCenterWidth(self.applyHorizontalScale(parseScale(value)))

	def carouselCenterHeight(self, value):  # Height of the focused carousel tile, if it differs from the other tiles.
		self.guiObject.setCarouselCenterHeight(self.applyVerticalScale(parseScale(value)))

	def carouselFocus(self, value):  # Slot (counted from 0) of the carousel that holds the selection, "center" (default) for the middle one.
		try:
			self.guiObject.setCarouselFocus(parseCarouselFocus(value))
		except ValueError:
			print("[Skin] Error: Invalid carouselFocus '%s'!  Must be 'center' or a slot number such as '1'." % value)

	def pointer(self, value):
		(name, pos) = value.split(":")
		pos = parsePosition(pos, self.scaleTuple)
		ptr = loadPixmap(name, self.desktop)
		self.guiObject.setPointer(0, ptr, pos)

	def seek_pointer(self, value):
		(name, pos) = value.split(":")
		pos = parsePosition(pos, self.scaleTuple)
		ptr = loadPixmap(name, self.desktop)
		self.guiObject.setPointer(1, ptr, pos)

	def hidePointerOnZeroLength(self, value):
		self.guiObject.setHidePointerOnZeroLength(int(parseBoolean("hidePointerOnZeroLength", value)))

	def shadowOffset(self, value):
		self.guiObject.setShadowOffset(parsePosition(value, self.scaleTuple))

	def noWrap(self, value):
		self.guiObject.setNoWrap(int(parseBoolean("nowrap", value)))

	def ellipsis(self, value):
		self.guiObject.setEllipsis(int(parseBoolean("ellipsis", value)))

	def split(self, value):
		pass

	def colposition(self, value):
		pass

	def dividechar(self, value):
		pass

	def resolution(self, value):
		pass


def ifHasValue(value, function):
	return function(value) if value is not None else None


def applyScrollbar(guiObject):
	global scrollbarStyle
	if scrollbarStyle is None:
		return
	guiObject.setScrollbarWidth(scrollbarStyle["width"])
	if "height" in scrollbarStyle and hasattr(guiObject, "setScrollbarHeight"):
		guiObject.setScrollbarHeight(scrollbarStyle["height"])
	guiObject.setScrollbarBorderWidth(scrollbarStyle["borderWidth"])
	guiObject.setScrollbarBorderColor(scrollbarStyle["borderColor"])
	guiObject.setScrollbarForegroundColor(scrollbarStyle["foregroundColor"])
	guiObject.setScrollbarBackgroundColor(scrollbarStyle["backgroundColor"])
	ifHasValue(scrollbarStyle.get("pixmap"), guiObject.setScrollbarPixmap)
	ifHasValue(scrollbarStyle.get("backgroundPixmap"), guiObject.setScrollbarBackgroundPixmap)
	guiObject.setScrollbarMode(scrollbarStyle["mode"])


def applySlider(guiObject, defaultWidth, defaultBorderWidth):
	global scrollbarStyle
	if scrollbarStyle:
		defaultWidth = scrollbarStyle["width"]
		defaultBorderWidth = scrollbarStyle.get("borderWidth", defaultBorderWidth)
		guiObject.setBorderColor(scrollbarStyle["borderColor"])
		guiObject.setForegroundColor(scrollbarStyle["foregroundColor"])
		guiObject.setBackgroundColor(scrollbarStyle["backgroundColor"])
		ifHasValue(scrollbarStyle.get("pixmap"), guiObject.setPixmap)
		ifHasValue(scrollbarStyle.get("backgroundPixmap"), guiObject.setBackgroundPixmap)
	guiObject.setBorderWidth(defaultBorderWidth)
	return defaultWidth


def applySingleAttribute(guiObject, desktop, attrib, value, scale=((1, 1), (1, 1))):
	# Is anyone still using applySingleAttribute?
	AttributeParser(guiObject, desktop, scale).applyOne(attrib, value)


def applyAllAttributes(guiObject, desktop, attributes, scale):
	AttributeParser(guiObject, desktop, scale).applyAll(attributes)


def reloadWindowStyles():
	for screenID in windowStyles:
		desktop, screenID, domSkin, pathSkin, scope = windowStyles[screenID]
		loadSingleSkinData(desktop, screenID, domSkin, pathSkin, scope)


def loadSingleSkinData(desktop, screenID, domSkin, pathSkin, scope=SCOPE_CURRENT_SKIN):
	"""Loads skin data like colors, windowstyle etc."""
	assert domSkin.tag == "skin", "root element in skin must be 'skin'!"
	global colors, fonts, menus, menuicons, parameters, screens, setups, switchPixmap, scrollbarStyle, xres, yres, subtitleFonts
	for tag in domSkin.findall("output"):
		scrnID = int(tag.attrib.get("id", GUI_SKIN_ID))
		if scrnID == GUI_SKIN_ID:
			for res in tag.findall("resolution"):
				xres = res.attrib.get("xres")
				xres = int(xres) if xres else 720
				yres = res.attrib.get("yres")
				yres = int(yres) if yres else 576
				bpp = res.attrib.get("bpp")
				bpp = int(bpp) if bpp else 32
				# print("[Skin] DEBUG: Resolution xres=%d, yres=%d, bpp=%d." % (xres, yres, bpp))
				if bpp != 32:
					pass  # Load palette (Not yet implemented!)

				fonts["Body"] = applySkinFactor(*BodyFont)

				# Only add font aliases here for lists that are not part of enigma2 repo.
				# Font aliases for modules in this repository should be dealt with directly in the corresponding py, not here.
				fonts["Dreamexplorer"] = fonts["Body"]
				fonts["ExpandableList"] = fonts["Body"]
				fonts["ImsSelectionList"] = applySkinFactor("Regular", 22, 30)
				fonts["PartnerBoxBouquetList0"] = applySkinFactor("Regular", 20, 30)
				fonts["PartnerBoxBouquetList1"] = applySkinFactor("Regular", 18)
				fonts["PartnerBoxChannelList0"] = applySkinFactor("Regular", 20, 70)
				fonts["PartnerBoxChannelList1"] = applySkinFactor("Regular", 18)
				fonts["PartnerBoxChannelEPGList0"] = applySkinFactor("Regular", 22, 30)
				fonts["PartnerBoxE2TimerMenu0"] = applySkinFactor("Regular", 20, 70)
				fonts["PartnerBoxE2TimerMenu1"] = applySkinFactor("Regular", 18)
				fonts["PartnerBoxEntryList0"] = applySkinFactor("Regular", 20, 30)
				fonts["PartnerBoxEntryList1"] = applySkinFactor("Regular", 18)
				fonts["SelectionList"] = applySkinFactor("Regular", 22, 30)  # EPG Importer expandable sources list

				# Only add parameters here for lists that are not part of enigma2 repo.
				# Parameters for modules in this repository should be dealt with directly in the corresponding py, not here.
				parameters["AutotimerListChannels"] = applySkinFactor(2, 40, 3, 21)
				parameters["AutotimerListDays"] = applySkinFactor(1, 26, 3, 17)
				parameters["AutotimerListHasTimespan"] = applySkinFactor(103, 3, 100, 17)
				parameters["AutotimerListIcon"] = applySkinFactor(2, -1, 24, 24)
				parameters["AutotimerListRectypeicon"] = applySkinFactor(26, 3, 20, 20)
				parameters["AutotimerListTimerName"] = applySkinFactor(50, 3, 18, 21)
				parameters["AutotimerListTimespan"] = applySkinFactor(2, 26, 3, 17)
				parameters["DreamexplorerIcon"] = applySkinFactor(12, 3, 20, 20)
				parameters["DreamexplorerName"] = applySkinFactor(40, 2, 1000, 22)
				parameters["ExpandableListCategory"] = applySkinFactor(45, 0, 655, 25)
				parameters["ExpandableListIcon"] = applySkinFactor(5, 0, 30, 25)
				parameters["ExpandableListItem"] = applySkinFactor(80, 3, 620, 25)
				parameters["ExpandableListLock"] = applySkinFactor(45, 1, 25, 24)
				parameters["PartnerBoxBouquetListName"] = applySkinFactor(0, 0, 30)
				parameters["PartnerBoxChannelListName"] = applySkinFactor(0, 0, 30)
				parameters["PartnerBoxChannelListTime"] = applySkinFactor(0, 50, 150, 20)
				parameters["PartnerBoxChannelListTitle"] = applySkinFactor(0, 30, 20)
				parameters["PartnerBoxE1TimerState"] = applySkinFactor(170, 50, 170, 20)
				parameters["PartnerBoxE1TimerTime"] = applySkinFactor(0, 50, 170, 20)
				parameters["PartnerBoxE2TimerIcon"] = applySkinFactor(510, 5, 20, 20)
				parameters["PartnerBoxE2TimerIconRepeat"] = applySkinFactor(510, 30, 20, 20)
				parameters["PartnerBoxE2TimerState"] = applySkinFactor(150, 50, 150, 20)
				parameters["PartnerBoxE2TimerTime"] = applySkinFactor(0, 50, 150, 20)
				parameters["PartnerBoxEntryListName"] = applySkinFactor(5, 0, 150, 25)
				parameters["PartnerBoxEntryListIP"] = applySkinFactor(120, 0, 150, 25)
				parameters["PartnerBoxEntryListPort"] = applySkinFactor(270, 0, 100, 25)
				parameters["PartnerBoxEntryListType"] = applySkinFactor(410, 0, 100, 25)
				parameters["PartnerBoxTimerName"] = applySkinFactor(0, 30, 20)
				parameters["PartnerBoxTimerServicename"] = applySkinFactor(0, 0, 30)
				parameters["SelectionListDescr"] = applySkinFactor(32, 3, 650, 30)  # EPG Importer expandable sources list
				parameters["SelectionListLock"] = applySkinFactor(0, 2, 28, 24)  # EPG Importer expandable sources list
				parameters["SHOUTcastListItem"] = applySkinFactor(20, 18, 22, 69, 20, 23, 43, 22)

	for tag in domSkin.findall("include"):
		filename = tag.attrib.get("filename")
		conditional = not (c := tag.attrib.get("conditional")) or eval(c)
		if filename and conditional:
			resolved = resolveFilename(scope, filename, path_prefix=pathSkin)
			if isfile(resolved):
				loadSkin(resolved, scope=scope, desktop=desktop, screenID=screenID)
			else:
				raise SkinError("Tag 'include' needs an existing filename, got filename '%s' (%s)" % (filename, resolved))

	for scrollbar in domSkin.findall("scrollbarstyle"):
		def loadResolvedPixmap(filename):
			if filename:
				resolved = resolveFilename(scope, filename, path_prefix=pathSkin)
				if isfile(resolved):
					return LoadPixmap(resolved)
				else:
					print("[Skin] Pixmap %s can't be loaded" % filename)

		scrollbarStyle = {
			"width": parseScale(scrollbar.attrib.get("width", 10)),
			"borderWidth": parseScale(scrollbar.attrib.get("borderWidth", 1)),
			"borderColor": parseColor(scrollbar.attrib.get("borderColor", "white")),
			"foregroundColor": parseColor(scrollbar.attrib.get("foregroundColor", "white")),
			"backgroundColor": parseColor(scrollbar.attrib.get("backgroundColor", "black")),
			"pixmap": loadResolvedPixmap(scrollbar.attrib.get("pixmap")),
			"backgroundPixmap": loadResolvedPixmap(scrollbar.attrib.get("backgroundPixmap")),
			"mode": parseScrollbarMode(scrollbar.attrib.get("mode", "showOnDemand"))
		}

	for tag in domSkin.findall("switchpixmap"):
		for pixmap in tag.findall("pixmap"):
			name = pixmap.attrib.get("name")
			filename = pixmap.attrib.get("filename")
			resolved = resolveFilename(scope, filename, path_prefix=pathSkin)
			if name and isfile(resolved):
				switchPixmap[name] = LoadPixmap(resolved, cached=True)
			else:
				raise SkinError("Tag 'pixmap' needs a name and existing filename, got name='%s' and filename='%s' (%s)" % (name, filename, resolved))
	for tag in domSkin.findall("colors"):
		for color in tag.findall("color"):
			name = color.attrib.get("name")
			color = color.attrib.get("value")
			if name and color:
				colors[name] = parseColor(color)
				# print("[Skin] DEBUG: Color name='%s', color='%s'." % (name, color))
			else:
				raise SkinError("Tag 'color' needs a name and color, got name='%s' and color='%s'" % (name, color))
	for tag in domSkin.findall("fonts"):
		for font in tag.findall("font"):
			filename = font.attrib.get("filename", "<NONAME>")
			name = font.attrib.get("name", "Regular")
			scale = font.attrib.get("scale")
			scale = int(scale) if scale and scale.isdigit() else 100
			isReplacement = font.attrib.get("replacement") and True or False
			render = font.attrib.get("render")
			render = int(render) if render and render.isdigit() else 0
			resolved = resolveFilename(SCOPE_FONTS, filename, path_prefix=pathSkin)
			if isfile(resolved) and name:
				addFont(resolved, name, scale, isReplacement, render)
				# Log provided by C++ addFont code.
				# print("[Skin] DEBUG: Font filename='%s', path='%s', name='%s', scale=%d, isReplacement=%s, render=%d." % (filename, resolved, name, scale, isReplacement, render))
			else:
				raise SkinError("Tag 'font' needs an existing filename and name, got filename='%s' (%s) and name='%s'" % (filename, resolved, name))
		fallbackFont = resolveFilename(SCOPE_FONTS, "fallback.font", path_prefix=pathSkin)
		if isfile(fallbackFont):
			addFont(fallbackFont, "Fallback", 100, -1, 0)
		# else:  # As this is optional don't raise an error.
		# 	raise SkinError("Fallback font '%s' not found" % fallbackFont)
		for alias in tag.findall("alias"):
			name = alias.attrib.get("name")
			font = alias.attrib.get("font")
			size = parseScale(alias.attrib.get("size"))
			height = parseScale(alias.attrib.get("height", size))  # To be calculated some day.
			width = parseScale(alias.attrib.get("width", size))  # To be calculated some day.
			if name and font and size:
				fonts[name] = (font, size, height, width)
				# print("[Skin] Add font alias: name='%s', font='%s', size=%d, height=%s, width=%d." % (name, font, size, height, width))
			else:
				raise SkinError("Tag 'alias' needs a name, font and size, got name='%s', font'%s' and size='%s'" % (name, font, size))
	for tag in domSkin.findall("parameters"):
		for parameter in tag.findall("parameter"):
			name = parameter.attrib.get("name")
			value = parameter.attrib.get("value")
			if name and value:
				parameters[name] = list(map(parseParameter, [x.strip() for x in value.split(",")])) if "," in value else parseParameter(value)
			else:
				raise SkinError("Tag 'parameter' needs a name and value, got name='%s' and size='%s'" % (name, value))
	for tag in domSkin.findall("servicelisttemplates"):
		parseServiceListTemplates(tag, scope, pathSkin)
	for tag in domSkin.findall("menus"):
		for menu in tag.findall("menu"):
			key = menu.attrib.get("key")
			image = menu.attrib.get("image")
			if key and image:
				menus[key] = image
				# print("[Skin] DEBUG: Menu key='%s', image='%s'." % (key, image))
			else:
				raise SkinError("Tag 'menu' needs key and image, got key='%s' and image='%s'" % (key, image))
	for tag in domSkin.findall("menuicons"):
		for menuicon in tag.findall("menuicon"):
			key = menuicon.attrib.get("key")
			image = menuicon.attrib.get("image")
			if key and image:
				menuicons[key] = image
				# print("[Skin] DEBUG: Menuicon key='%s', image='%s'." % (key, image))
			else:
				raise SkinError("Tag 'menuicon' needs key and image, got key='%s' and image='%s'" % (key, image))
	for tag in domSkin.findall("screens"):
		for screen in tag.findall("screen"):
			key = screen.attrib.get("key")
			image = screen.attrib.get("image")
			if key and image:
				screens[key] = image
				# print("[Skin] DEBUG: Screen key='%s', image='%s'." % (key, image))
			else:
				raise SkinError("Tag 'screen' needs key and image, got key='%s' and image='%s'" % (key, image))
	for tag in domSkin.findall("setups"):
		for setup in tag.findall("setup"):
			key = setup.attrib.get("key")
			image = setup.attrib.get("image")
			if key and image:
				setups[key] = image
				# print("[Skin] DEBUG: Setup key='%s', image='%s'." % (key, image))
			else:
				raise SkinError("Tag 'setup' needs key and image, got key='%s' and image='%s'" % (key, image))
	for tag in domSkin.findall("subtitles"):
		from enigma import eSubtitleWidget
		scale = ((1, 1), (1, 1))
		for substyle in tag.findall("sub"):
			font = parseFont(substyle.attrib.get("font"), scale)
			col = substyle.attrib.get("foregroundColor")
			if col:
				foregroundColor = parseColor(col)
				haveColor = 1
			else:
				foregroundColor = gRGB(0xFFFFFF)
				haveColor = 0
			col = substyle.attrib.get("borderColor")
			if col:
				borderColor = parseColor(col)
			else:
				borderColor = gRGB(0)
			borderwidth = substyle.attrib.get("borderWidth")
			if borderwidth is None:
				borderWidth = 3  # Default: Use a subtitle border.
			else:
				borderWidth = int(borderwidth)
			font_data = {}
			font_str = substyle.attrib.get("font")
			font_split = font_str.split(";")
			font_face = font_split[0].strip()
			font_size = 0
			if len(font_split) > 1:
				font_size = int(font_split[1])
			font_data["font_face"] = font_face
			font_data["font_size"] = font_size
			font_data["foregroundColor"] = foregroundColor
			font_data["borderColor"] = borderColor
			font_data["borderWidth"] = borderWidth
			subtitleFonts[substyle.attrib.get("name")] = font_data
			face = eSubtitleWidget.__dict__[substyle.attrib.get("name")]
			eSubtitleWidget.setFontStyle(face, font, haveColor, foregroundColor, borderColor, borderWidth)
	for tag in domSkin.findall("windowstyle"):
		style = eWindowStyleSkinned()
		scrnID = int(tag.attrib.get("id", GUI_SKIN_ID))
		font = gFont("Regular", 20)  # Default
		offset = eSize(20, 5)  # Default
		for title in tag.findall("title"):
			offset = parseSize(title.attrib.get("offset"), ((1, 1), (1, 1)))
			font = parseFont(title.attrib.get("font"), ((1, 1), (1, 1)))
		style.setTitleFont(font)
		style.setTitleOffset(offset)
		# print("[Skin] DEBUG: WindowStyle font, offset - '%s' '%s'." % (str(font), str(offset)))
		for borderset in tag.findall("borderset"):
			bsName = str(borderset.attrib.get("name"))
			for pixmap in borderset.findall("pixmap"):
				bpName = pixmap.attrib.get("pos")
				filename = pixmap.attrib.get("filename")
				if filename and bpName:
					png = loadPixmap(resolveFilename(scope, filename, path_prefix=pathSkin), desktop)
					try:
						style.setPixmap(eWindowStyleSkinned.__dict__[bsName], eWindowStyleSkinned.__dict__[bpName], png)
					except Exception:
						pass
				# print("[Skin] DEBUG: WindowStyle borderset name, filename - '%s' '%s'." % (bpName, filename))
		for color in tag.findall("color"):
			colorType = color.attrib.get("name")
			color = parseColor(color.attrib.get("color"))
			try:
				style.setColor(eWindowStyleSkinned.__dict__["col" + colorType], color)
			except Exception:
				raise SkinError("Unknown color type '%s'" % colorType)
			# print("[Skin] DEBUG: WindowStyle color type, color -" % (colorType, str(color)))
		x = eWindowStyleManager.getInstance()
		x.setStyle(scrnID, style)
	for tag in domSkin.findall("margin"):
		scrnID = int(tag.attrib.get("id", GUI_SKIN_ID))
		r = eRect(0, 0, 0, 0)
		v = tag.attrib.get("left")
		if v:
			r.setLeft(int(v))
		v = tag.attrib.get("top")
		if v:
			r.setTop(int(v))
		v = tag.attrib.get("right")
		if v:
			r.setRight(int(v))
		v = tag.attrib.get("bottom")
		if v:
			r.setBottom(int(v))
		# The "desktop" parameter is hard-coded to the GUI screen, so we must ask
		# for the one that this actually applies to.
		getDesktop(scrnID).setMargins(r)


class additionalWidget:
	def __init__(self):
		pass


# Class that makes a tuple look like something else. Some plugins just assume
# that size is a string and try to parse it. This class makes that work.
class SizeTuple(tuple):
	def split(self, *args):
		return str(self[0]), str(self[1])

	def strip(self, *args):
		return "%s,%s" % self

	def __str__(self):
		return "%s,%s" % self


class SkinContext:
	def __init__(self, parent=None, pos=None, size=None, font=None):
		self.spacing = 0
		if parent is not None and pos is not None:
			pos, size = parent.parse(pos, size, font)
			self.x, self.y = pos
			self.w, self.h = size
			self.scale = parent.scale
		else:
			self.x = None
			self.y = None
			self.w = None
			self.h = None
			self.scale = ((1, 1), (1, 1))

	def __str__(self):
		return "Context (%s,%s)+(%s,%s)" % (self.x, self.y, self.w, self.h)

	def parse(self, pos, size, font):
		if pos == "fill":
			pos = (self.x, self.y)
			size = (self.w, self.h)
			self.w = 0
			self.h = 0
		else:
			w, h = size.split(",")
			w = parseCoordinate(w, self.w, 0, font, self.scale[0])
			h = parseCoordinate(h, self.h, 0, font, self.scale[1])
			if pos == "bottom":
				pos = (self.x, self.y + self.h - h)
				size = (self.w, h)
				self.h -= h
			elif pos == "top":
				pos = (self.x, self.y)
				size = (self.w, h)
				self.h -= h
				self.y += h
			elif pos == "left":
				pos = (self.x, self.y)
				size = (w, self.h)
				self.x += w
				self.w -= w
			elif pos == "right":
				pos = (self.x + self.w - w, self.y)
				size = (w, self.h)
				self.w -= w
			else:
				size = (w, h)
				pos = pos.split(",")
				pos = (self.x + parseCoordinate(pos[0], self.w, size[0], font, self.scale[0]), self.y + parseCoordinate(pos[1], self.h, size[1], font, self.scale[1]))
		return (SizeTuple(pos), SizeTuple(size))


# A context that stacks things instead of aligning them.
#
class SkinContextStack(SkinContext):
	def parse(self, pos, size, font):
		if pos == "fill":
			pos = (self.x, self.y)
			size = (self.w, self.h)
		else:
			w, h = size.split(",")
			w = parseCoordinate(w, self.w, 0, font, self.scale[0])
			h = parseCoordinate(h, self.h, 0, font, self.scale[1])
			if pos == "bottom":
				pos = (self.x, self.y + self.h - h)
				size = (self.w, h)
			elif pos == "top":
				pos = (self.x, self.y)
				size = (self.w, h)
			elif pos == "left":
				pos = (self.x, self.y)
				size = (w, self.h)
			elif pos == "right":
				pos = (self.x + self.w - w, self.y)
				size = (w, self.h)
			else:
				size = (w, h)
				pos = pos.split(",")
				pos = (self.x + parseCoordinate(pos[0], self.w, size[0], font, self.scale[0]), self.y + parseCoordinate(pos[1], self.h, size[1], font, self.scale[1]))
		return (SizeTuple(pos), SizeTuple(size))


class SkinContextVertical(SkinContext):
	def __init__(self, parent=None, pos=None, size=None, font=None):
		super().__init__(parent, pos, size, font)
		self.by = self.h + self.y
		self.bh = self.h
		self.bottomCount = 0

	def parse(self, pos, size, font):
		if pos == "fill":
			pos = (self.x, self.y)
			size = (self.w, self.h)
			self.w = 0
			self.h = 0
		else:
			(width, height) = size.split(",")
			width = parseCoordinate(width, self.w, 0, font, self.scale[0])
			height = parseCoordinate(height, self.h, 0, font, self.scale[1])
			left = self.x
			positions = pos.split(",")
			if len(positions) == 2 and positions[1] in ("top", "bottom") and positions[0].isdigit():
				left += int(int(positions[0]) * self.scale[0][0] / self.scale[0][1])
				pos = positions[1]
			if pos == "bottom":
				if self.bottomCount:
					self.by -= self.spacing
				self.bottomCount += 1
				self.by = self.by - height
				pos = (left, self.by)
				size = (width, height)
				self.h -= (height + self.spacing)
			elif pos == "top":
				pos = (left, self.y)
				size = (width, height)
				self.h -= (height + self.spacing)
				self.y += (height + self.spacing)
			elif pos == "center":
				originY = self.by - self.bh
				pos = (left, originY + (self.bh - height) // 2)
				size = (width, height)
			else:
				size = (width, height)
				pos = pos.split(",")
				pos = (self.x + parseCoordinate(pos[0], self.w, size[0], font, self.scale[0]), self.y + parseCoordinate(pos[1], self.h, size[1], font, self.scale[1]))
				self.h -= (height + self.spacing)
				self.y += (height + self.spacing)
		# print(f"[Skin] SkinContextVertical DEBUG: Scale={self.scale}, Pos={SizeTuple(pos)}, Size={SizeTuple(size)}.")
		return (SizeTuple(pos), SizeTuple(size))


class SkinContextHorizontal(SkinContext):
	def __init__(self, parent=None, pos=None, size=None, font=None):
		super().__init__(parent, pos, size, font)
		self.rx = self.w + self.x
		self.rw = self.w
		self.rightCount = 0

	def parse(self, pos, size, font):
		if pos == "fill":
			pos = (self.x, self.y)
			size = (self.w, self.h)
			self.w = 0
			self.h = 0
		else:
			(width, height) = size.split(",")
			width = parseCoordinate(width, self.w, 0, font, self.scale[0])
			height = parseCoordinate(height, self.h, 0, font, self.scale[1])
			top = self.y
			positions = pos.split(",")
			if len(positions) == 2 and positions[0] in ("left", "right") and positions[1].isdigit():
				top += int(int(positions[1]) * self.scale[1][0] / self.scale[1][1])
				pos = positions[0]
			if pos == "left":
				pos = (self.x, top)
				size = (width, height)
				self.x += (width + self.spacing)
				self.w -= (width + self.spacing)
			elif pos == "right":
				if self.rightCount:
					self.rx -= self.spacing
				self.rightCount += 1
				self.rx -= width
				pos = (self.rx, top)
				size = (width, height)
				self.w -= (width + self.spacing)
			elif pos == "center":
				originX = self.rx - self.rw
				pos = (originX + (self.rw - width) // 2, top)
				size = (width, height)
			else:
				size = (width, height)
				pos = pos.split(",")
				pos = (self.x + parseCoordinate(pos[0], self.w, size[0], font, self.scale[0]), self.y + parseCoordinate(pos[1], self.h, size[1], font, self.scale[1]))
				self.w -= (width + self.spacing)
				self.x += (width + self.spacing)
		# print(f"[Skin] SkinContextHorizontal DEBUG: Scale={self.scale}, Pos={SizeTuple(pos)}, Size={SizeTuple(size)}.")
		return (SizeTuple(pos), SizeTuple(size))


def readSkin(screen, skin, names, desktop):
	if not isinstance(names, list):
		names = [names]
	for n in names:  # Try all skins, first existing one has priority.
		myScreen, path = domScreens.get(n, (None, None))
		if myScreen is not None:
			if screen.mandatoryWidgets is None:
				screen.mandatoryWidgets = []
			else:
				widgets = findWidgets(n)
			if screen.mandatoryWidgets == [] or all(item in widgets for item in screen.mandatoryWidgets):
				name = n  # Use this name for debug output.
				break
			else:
				print("[Skin] Warning: Skin screen '%s' rejected as it does not offer all the mandatory widgets '%s'!" % (n, ", ".join(screen.mandatoryWidgets)))
				myScreen = None
	else:
		name = "<embedded-in-%s>" % screen.__class__.__name__
	global currentScreenName
	currentScreenName = name
	if myScreen is None:  # Otherwise try embedded skin.
		myScreen = getattr(screen, "parsedSkin", None)
	if myScreen is None and getattr(screen, "skin", None):  # Try uncompiled embedded skin.
		if isinstance(screen.skin, list):
			print("[Skin] Resizable embedded skin template found in '%s'." % name)
			skin = screen.skin[0] % tuple([int(x * getSkinFactor()) for x in screen.skin[1:]])
		else:
			skin = screen.skin
		print("[Skin] Parsing embedded skin '%s'." % name)
		if isinstance(skin, tuple):
			for s in skin:
				candidate = fromstring(s)
				if candidate.tag == "screen":
					screenID = candidate.attrib.get("id", None)
					if (not screenID) or (int(screenID) == DISPLAY_SKIN_ID):
						myScreen = candidate
						break
			else:
				print("[Skin] No suitable screen found!")
		else:
			myScreen = fromstring(skin)
		if myScreen:
			screen.parsedSkin = myScreen
	if myScreen is None:
		print("[Skin] No skin to read or screen to display.")
		myScreen = screen.parsedSkin = fromstring("<screen></screen>")
	screen.skinAttributes = []
	skinPath = getattr(screen, "skin_path", path)
	context = SkinContextStack()
	s = desktop.bounds()
	context.x = s.left()
	context.y = s.top()
	context.w = s.width()
	context.h = s.height()
	resolution = tuple([int(x.strip()) for x in myScreen.attrib.get("resolution", f"{context.w},{context.h}").split(",")])
	context.scale = ((context.w, resolution[0]), (context.h, resolution[1]))
	del s
	collectAttributes(screen.skinAttributes, myScreen, context, skinPath, ignore=("name",))
	context = SkinContext(context, myScreen.attrib.get("position"), myScreen.attrib.get("size"))
	screen.additionalWidgets = []
	screen.renderer = []
	screen.stacks = []
	usedComponents = set()

	def processNone(widget, context, stack=None):
		pass

	stackOrder = 0

	stackAlignments = (  # The position keywords for a horizontal (layout 0) and a vertical stack, in order of priority.
		(("left", eWidget.eStackAlignLeft), ("right", eWidget.eStackAlignRight), ("center", eWidget.eStackAlignCenter)),
		(("top", eWidget.eStackAlignTop), ("bottom", eWidget.eStackAlignBottom), ("center", eWidget.eStackAlignCenter))
	)

	def processStackAddition(widget, stack, target):
		nonlocal stackOrder
		if stack:
			target.stackIndex = stack.index
			target.stackOrder = stackOrder  # Children must be stacked in skin (XML) order.
			stackOrder += 1
			pos = widget.attrib.get("position", "")
			align = next((align for keyword, align in stackAlignments[0 if stack.layout == 0 else 1] if keyword in pos), eWidget.eStackAlignNone)
			target.skinAttributes.append(("align", align))
		return target

	def processWidget(widget, context, stack=None):
		# Okay, we either have 1:1-mapped widgets ("old style"), or 1:n-mapped
		# widgets (source->renderer).
		wname = widget.attrib.get("name")
		wsource = widget.attrib.get("source")
		wconnection = widget.attrib.get("connection")
		wclass = widget.attrib.get("addon")
		source = None
		if wname is None and wsource is None and wclass is None:
			raise SkinError("The widget has no name, no source and no addon type specified")

		if wname:
			# print("[Skin] DEBUG: Widget name='%s'." % wname)
			usedComponents.add(wname)
			try:  # Get corresponding "gui" object.
				# if wclass:
				# 	relClass = my_import(".".join(("Components", wclass))).__dict__.get(wclass)
				# 	screen[wname] = relClass()
				# 	screen[wname].connectRelatedElement(wconnection, screen)
				attributes = screen[wname].skinAttributes = []
			except Exception:
				raise SkinError("Component with name '%s' was not found in skin of screen '%s'" % (wname, name))
			# assert screen[wname] is not Source
			collectAttributes(attributes, widget, context, skinPath, ignore=("name",))
			screen[wname] = processStackAddition(widget, stack, screen[wname])
		elif wsource:
			# print("[Skin] DEBUG: Widget source='%s'." % wsource)
			while True:  # Get corresponding source until we found a non-obsolete source.
				# Parse our current "wsource", which might specify a "related screen" before the dot,
				# for example to reference a parent, global or session-global screen.
				scr = screen
				path = wsource.split(".")  # Resolve all path components.
				while len(path) > 1:
					scr = screen.getRelatedScreen(path[0])
					if scr is None:
						# print("[Skin] DEBUG: wsource='%s', name='%s'." % (wsource, name))
						raise SkinError("Specified related screen '%s' was not found in screen '%s'" % (wsource, name))
					path = path[1:]
				source = scr.get(path[0])  # Resolve the source.
				if isinstance(source, ObsoleteSource):
					# If we found an "obsolete source", issue warning, and resolve the real source.
					print("[Skin] WARNING: SKIN '%s' USES OBSOLETE SOURCE '%s', USE '%s' INSTEAD!" % (name, wsource, source.newSource))
					print("[Skin] OBSOLETE SOURCE WILL BE REMOVED %s, PLEASE UPDATE!" % source.removalDate)
					if source.description:
						print("[Skin] Source description: '%s'." % source.description)
					wsource = source.newSource
				else:
					break  # Otherwise, use the source.
			if source is None:
				raise SkinError("The source '%s' was not found in screen '%s'" % (wsource, name))

			wrender = widget.attrib.get("render")
			if not wrender:
				if wsource:
					raise SkinError("For source '%s' a renderer must be defined with a 'render=' attribute" % wsource)
				elif wconnection:
					raise SkinError("For connection '%s' a renderer must be defined with a 'render=' attribute" % wconnection)
			for converter in widget.findall("convert"):
				ctype = converter.get("type")
				nostrip = converter.get("nostrip") and parseBoolean("nostrip", converter.get("nostrip"))
				assert ctype, "[Skin] The 'convert' tag needs a 'type' attribute!"
				# print("[Skin] DEBUG: Converter='%s'." % ctype)
				try:
					parms = converter.text if nostrip else converter.text.strip()
				except Exception:
					parms = ""
				# print("[Skin] DEBUG: Params='%s'." % parms)
				try:
					converterClass = my_import(".".join(("Components", "Converter", ctype))).__dict__.get(ctype)
				except ImportError:
					raise SkinError("Converter '%s' not found" % ctype)
				c = None
				for i in source.downstream_elements:
					if isinstance(i, converterClass) and i.converter_arguments == parms:
						c = i
				if c is None:
					c = converterClass(parms)
					c.connect(source)
				source = c
			try:
				rendererClass = my_import(".".join(("Components", "Renderer", wrender))).__dict__.get(wrender)
			except ImportError:
				raise SkinError("Renderer '%s' not found" % wrender)
			renderer = rendererClass()  # Instantiate renderer.
			if source:
				renderer.connect(source)  # Connect to source.
			attributes = renderer.skinAttributes = []
			collectAttributes(attributes, widget, context, skinPath, ignore=("render", "source"))
			renderer = processStackAddition(widget, stack, renderer)
			screen.renderer.append(renderer)
		elif wclass:
			try:
				addonClass = my_import(".".join(("Components", "Addons", wclass))).__dict__.get(wclass)
			except ImportError:
				raise SkinError("GUI Addon '%s' not found" % wclass)

			if not wconnection:
				raise SkinError("The widget is from addon type: %s , but no connection is specified." % wclass)

			i = 0
			wclassname_base = name + "_" + wclass + "_" + wconnection + "_"
			while wclassname_base + str(i) in usedComponents:
				i += 1
			wclassname = wclassname_base + str(i)

			usedComponents.add(wclassname)

			screen[wclassname] = addonClass()
			screen[wclassname].connectRelatedElement(wconnection, screen)
			attributes = screen[wclassname].skinAttributes = []
			collectAttributes(attributes, widget, context, skinPath, ignore=("addon",))
			screen[wclassname] = processStackAddition(widget, stack, screen[wclassname])

	def processApplet(widget, context, stack=None):
		try:
			codeText = widget.text.strip()
			widgetType = widget.attrib.get("type")
			code = compile(codeText, "skin applet", "exec")
		except Exception as err:
			raise SkinError("Applet failed to compile: '%s'" % str(err))
		if widgetType == "onLayoutFinish":
			screen.onLayoutFinish.append(code)
		elif widgetType == "onContentChanged":
			screen.onContentChanged.append(code)
		else:
			raise SkinError("Applet type '%s' is unknown" % widgetType)

	def processAdditionalWidget(widgetClass, widget, context, stack):
		item = additionalWidget()
		item.widget = widgetClass
		item.skinAttributes = []
		collectAttributes(item.skinAttributes, widget, context, skinPath, ignore=("name",))
		item = processStackAddition(widget, stack, item)
		screen.additionalWidgets.append(item)
		if stack:
			stack.children.append(item)

	def processLabel(widget, context, stack=None):
		processAdditionalWidget(eLabel, widget, context, stack)

	def processPixmap(widget, context, stack=None):
		processAdditionalWidget(ePixmap, widget, context, stack)

	def processRectangle(widget, context, stack=None):
		processAdditionalWidget(eRectangle, widget, context, stack)

	def processScreen(widget, context, stack=None):
		for w in list(widget):
			conditional = w.attrib.get("conditional")
			if conditional and not [i for i in conditional.split(",") if i in screen]:
				continue
			objecttypes = w.attrib.get("objectTypes", "").split(",")
			if len(objecttypes) > 1 and (objecttypes[0] not in screen or not [i for i in objecttypes[1:] if i == screen[objecttypes[0]].__class__.__name__]):
				continue
			objecttypesinverted = w.attrib.get("objectTypesInverted", "").split(",")
			if len(objecttypesinverted) > 1 and (objecttypesinverted[0] not in screen or [i for i in objecttypesinverted[1:] if i == screen[objecttypesinverted[0]].__class__.__name__]):
				continue
			p = processors.get(w.tag, processNone)
			try:
				p(w, context, stack)
			except SkinError as err:
				print("[Skin] Error in screen '%s' widget '%s' %s!" % (name, w.tag, str(err)))
				import traceback
				traceback.print_exc()

	def processPanel(widget, context, stack=None):
		n = widget.attrib.get("name")
		if n:
			try:
				s = domScreens[n]
			except KeyError:
				print("[Skin] Error: Unable to find screen '%s' referred in screen '%s'!" % (n, name))
			else:
				processScreen(s[0], context)
		layout = widget.attrib.get("layout")
		cc = SkinContextStack if layout == "stack" else SkinContext
		try:
			c = cc(context, widget.attrib.get("position"), widget.attrib.get("size"), widget.attrib.get("font"))
		except Exception as err:
			raise SkinError("Failed to create skin context (position='%s', size='%s', font='%s') in context '%s': %s" % (widget.attrib.get("position"), widget.attrib.get("size"), widget.attrib.get("font"), context, err))
		processScreen(widget, c)

	def processStack(widget, context, stack=None):
		item = additionalWidget()
		item.widget = eStack
		layout = widget.attrib.get("layout")
		item.layout = 0 if layout == "horizontal" else 1
		classes = {
			"vertical": SkinContextVertical,
			"horizontal": SkinContextHorizontal,
		}
		contextClass = classes.get(layout, SkinContext)
		try:
			item.skinAttributes = []
			item.children = []
			contextScreen = contextClass(context, widget.attrib.get("position"), widget.attrib.get("size"), widget.attrib.get("font"))
			spacing = widget.attrib.get("spacing")
			if spacing:
				axisScale = contextScreen.scale[0 if item.layout == 0 else 1]  # Spacing runs along the stack's layout axis.
				contextScreen.spacing = int(int(spacing) * axisScale[0] / axisScale[1])
			item.index = len(screen.stacks)
			item.skinAttributes.append(("size", (contextScreen.w, contextScreen.h)))
			item.skinAttributes.append(("position", (contextScreen.x, contextScreen.y)))
			item.skinAttributes.append(("spacing", contextScreen.spacing))
			item = processStackAddition(widget, stack, item)
			screen.stacks.append(item)
		except Exception as err:
			raise SkinError(f"Failed to create skin context (position='{widget.attrib.get('position')}', size='{widget.attrib.get('size')}', font='{widget.attrib.get('font')}') in context '{context}': {err}")
		processScreen(widget, contextScreen, item)
		if stack:
			stack.children.append(item)

	processors = {
		None: processNone,
		"widget": processWidget,
		"applet": processApplet,
		"eLabel": processLabel,
		"ePixmap": processPixmap,
		"eRectangle": processRectangle,
		"eStack": processStack,
		"panel": processPanel
	}

	try:
		msg = " from list '%s'" % ", ".join(names) if len(names) > 1 else ""
		posX = "?" if context.x is None else str(context.x)
		posY = "?" if context.y is None else str(context.y)
		sizeW = "?" if context.w is None else str(context.w)
		sizeH = "?" if context.h is None else str(context.h)
		print("[Skin] Processing screen '%s'%s, position=(%s, %s), size=(%s x %s) for module '%s'." % (name, msg, posX, posY, sizeW, sizeH, screen.__class__.__name__))
		context.x = 0  # Reset offsets, all components are relative to screen coordinates.
		context.y = 0
		processScreen(myScreen, context)
	except Exception as err:
		print("[Skin] Error in screen '%s', %s: %s!" % (name, type(err).__name__, str(err)))
		import traceback
		traceback.print_exc()

	# This may look pointless, but it unbinds "screen" from the nested scope. A better
	# solution is to avoid the nested scope above and use the context object to pass
	# things around.
	screen = None
	usedComponents = None
	currentScreenName = None


def findWidgets(name):
	"""
	Return a set of all the widgets found in a screen. Panels will be expanded
	recursively until all referenced widgets are captured. This code only performs
	a simple scan of the XML and no skin processing is performed.
	"""
	def recurseNamelessPanel(panel):
		widgets = panel.findall("widget")
		if widgets is not None:
			for widget in widgets:
				name = widget.get("name", None)
				if name is not None:
					widgetSet.add(name)
				source = widget.get("source", None)
				if source is not None:
					widgetSet.add(source)
		panels = panel.findall("panel")
		if panels is not None:
			for childPanel in panels:
				name = childPanel.get("name", None)
				if name:
					widgetSet.update(findWidgets(name))
				else:
					recurseNamelessPanel(childPanel)

	widgetSet = set()
	element, path = domScreens.get(name, (None, None))
	if element is not None:
		widgets = element.findall("widget")
		if widgets is not None:
			for widget in widgets:
				name = widget.get("name", None)
				if name is not None:
					widgetSet.add(name)
				source = widget.get("source", None)
				if source is not None:
					widgetSet.add(source)
				addonConnection = widget.get("connection", None)
				if addonConnection is not None:
					for x in addonConnection.split(","):
						widgetSet.add(x)
		panels = element.findall("panel")
		if panels is not None:
			for panel in panels:
				name = panel.get("name", None)
				if name:
					widgetSet.update(findWidgets(name))
				else:
					recurseNamelessPanel(panel)
	return widgetSet


def getSkinFactor():
	"""
	Return a scaling factor (float) that can be used to rescale screen displays
	to suit the current resolution of the screen.  The scales are based on a
	default screen resolution of HD (720p).  That is the scale factor for a HD
	screen will be 1.
	"""
	skinfactor = getDesktop(GUI_SKIN_ID).size().height() / 720.0
	# if skinfactor not in [0.8, 1, 1.5, 3, 6]:
	# 	print("[Skin] Warning: Unexpected result for getSkinFactor '%0.4f'!" % skinfactor)
	return skinfactor


def applySkinFactor(*d):
	"""
	Multiply the numeric input by the skin factor
	and return the result as an integer.
	"""
	factor = getSkinFactor()
	if len(d) == 1:
		return int(d[0] * factor)
	return tuple(int(value * factor) if isinstance(value, (int, float)) else value for value in d)


def findSkinScreen(names):
	"""
	Search the domScreens dictionary to see if any of the screen names provided
	have a skin based screen.  This will allow coders to know if the named
	screen will be skinned by the skin code.  A return of None implies that the
	code must provide its own skin for the screen to be displayed to the user.
	"""
	if not isinstance(names, list):
		names = [names]
	for name in names:  # Try all names given, the first one found is the one that will be used by the skin engine.
		screen, path = domScreens.get(name, (None, None))
		if screen is not None:
			return name
	return None


def dump(x, i=0):
	print(" " * i + str(x))
	try:
		for n in x.childNodes:
			dump(n, i + 1)
	except Exception:
		None
