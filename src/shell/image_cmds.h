/*
 * image_cmds.h - `image DEVICE FILE` (root): copy a whole disk or
 * partition into a file, sector by sector, with a map of what could not be
 * read; `image --resume DEVICE FILE` continues and retries the bad parts.
 */
#ifndef SHELL_IMAGE_CMDS_H
#define SHELL_IMAGE_CMDS_H

void cmd_image(const char *args);

#endif
