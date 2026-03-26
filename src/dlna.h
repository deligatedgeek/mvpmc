#ifndef DLNA_H
#define DLNA_H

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

#include "mvpmc.h"

#define DLNA_FRIENDLY_NAME "mvpmc DLNA"
#define DLNA_HTTP_PORT     49152

typedef enum {
	DLNA_STOPPED,
	DLNA_PLAYING,
	DLNA_PAUSED,
} dlna_transport_state_t;

extern video_callback_t dlna_functions;

extern int dlna_init(void);
extern void dlna_stop(void);
extern void dlna_exit(void);

#endif /* DLNA_H */
