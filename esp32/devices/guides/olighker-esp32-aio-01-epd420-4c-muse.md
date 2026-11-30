# OLIGHKER-ESP32-AIO-01-EPD420-4C-MUSE

A 400x300 display with black, white, red and yellow ink. It has no audio.
A full refresh takes several seconds. The last image stays visible without power.

Today combines weather, agenda, tasks and mail. Use display.show_weather
for forecasts with icons. Include the city and its local date with any
HH:MM update. Use display.show_items for agenda, tasks, mail or other
lists the owner can open. For mail, send the requested number up to ten
with each message body. Mark excerpts truncated. An empty list clears the
section. Use display.show_dashboard for the combined summary and update
time. A summary does not replace existing structured details. The clock
is a separate view. Use native tools for text and tables for sharp output.

UP/DOWN switch Today pages or select entries. Short MODE opens a selected
item. In a reader, UP/DOWN turn pages and short MODE returns to the list.
Hold MODE from the list to return to Today. On Today, short MODE opens the
TF file browser. UP/DOWN browse pages or photos. Hold MODE to start viewing
photos or to leave the photo viewer. display.list_tf lists files.
display.draw_tf can find baseline RGB JPEGs without a filename.
display.tf_gallery controls the TF slideshow.

For photos use display.show_photo with a private workspace .epd4 path.
E4P1 is the ASCII magic followed by 30000 packed bytes and their CRC32 in
little-endian order. Fit the image on a 400x300 white canvas. Palette
indices are black (27,26,28), white (255,255,255), yellow (231,193,49),
red (176,43,49). Pack four pixels per byte from
bits 7:6 to 1:0, left to right, top to bottom. display.show_animation
restores the status screen.
