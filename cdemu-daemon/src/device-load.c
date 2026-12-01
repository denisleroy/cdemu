/*
 *  CDEmu daemon: device - disc load/unload
 *  Copyright (C) 2006-2026 Rok Mandeljc
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with this program; if not, write to the Free Software Foundation, Inc.,
 *  51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

#include "cdemu.h"
#include "device-private.h"

#define __debug__ "Device"


/**********************************************************************\
 *                              Load disc                             *
\**********************************************************************/
static gboolean cdemu_device_load_disc_private (CdemuDevice *self, gchar **filenames, GVariant *options, GError **error)
{
    gint medium_type;

    /* Well, we won't do anything if we're already loaded */
    if (self->priv->loaded) {
        CDEMU_DEBUG(self, DAEMON_DEBUG_MMC, "%s: device already loaded", __debug__);
        g_set_error(error, CDEMU_ERROR, CDEMU_ERROR_ALREADY_LOADED, Q_("Device is already loaded!"));
        return FALSE;
    }

    /* Set options to the context */
    mirage_context_clear_options(self->priv->mirage_context);
    for (guint i = 0; i < g_variant_n_children(options); i++) {
        gchar *key;
        GVariant *value;

        g_variant_get_child(options, i, "{sv}", &key, &value);
        mirage_context_set_option(self->priv->mirage_context, key, value);
    }

    /* Load... */
    self->priv->disc = mirage_context_load_image(self->priv->mirage_context, filenames, error);

    /* Check if loading succeeded */
    if (!self->priv->disc) {
        return FALSE;
    }

    /* Mark loaded discs as non-writable */
    self->priv->recordable_disc = FALSE;
    self->priv->rewritable_disc = FALSE;
    self->priv->disc_closed = TRUE;

    /* Loading succeeded */
    self->priv->loaded = TRUE;

    /* Set current profile (and modify feature flags accordingly */
    medium_type = mirage_disc_get_medium_type(self->priv->disc);
    switch (medium_type) {
        case MIRAGE_MEDIUM_CD: {
            cdemu_device_set_profile(self, ProfileIndex_CDROM);
            break;
        }
        case MIRAGE_MEDIUM_DVD: {
            cdemu_device_set_profile(self, ProfileIndex_DVDROM);
            break;
        }
        case MIRAGE_MEDIUM_BD: {
            cdemu_device_set_profile(self, ProfileIndex_BDROM);
            break;
        }
        default: {
            CDEMU_DEBUG(self, DAEMON_DEBUG_WARNING, "%s: unknown media type: 0x%X!", __debug__, medium_type);
            break;
        }
    }

    /* Signal event */
    self->priv->media_event = MEDIA_EVENT_NEW_MEDIA;
    self->priv->media_event_no_unit_attention = FALSE;

    /* Send notification */
    g_signal_emit_by_name(self, "status-changed", NULL);

    return TRUE;
}

gboolean cdemu_device_load_disc (CdemuDevice *self, gchar **filenames, GVariant *options, GError **error)
{
    gboolean succeeded = TRUE;

    /* Load */
    g_mutex_lock(self->priv->device_mutex);
    succeeded = cdemu_device_load_disc_private(self, filenames, options, error);
    g_mutex_unlock(self->priv->device_mutex);

    return succeeded;
}

/**********************************************************************\
 *                    Recording state helpers                         *
\**********************************************************************/
/* Releases the disc and all recording-related state, but leaves the
 * stored blank disc settings intact */
static void cdemu_device_release_disc (CdemuDevice *self)
{
    if (self->priv->disc) {
        g_object_unref(self->priv->disc);
        self->priv->disc = NULL;
    }

    if (self->priv->open_track) {
        g_object_unref(self->priv->open_track);
        self->priv->open_track = NULL;
    }

    if (self->priv->open_session) {
        g_object_unref(self->priv->open_session);
        self->priv->open_session = NULL;
    }

    if (self->priv->image_writer) {
        g_object_unref(self->priv->image_writer);
        self->priv->image_writer = NULL;
    }

    if (self->priv->cue_entry) {
        g_object_unref(self->priv->cue_entry);
        self->priv->cue_entry = NULL;
    }

    if (self->priv->cue_sheet) {
        g_object_unref(self->priv->cue_sheet);
        self->priv->cue_sheet = NULL;
    }

    self->priv->disc_closed = FALSE;
    self->priv->recordable_disc = FALSE;
    self->priv->rewritable_disc = FALSE;
    self->priv->num_written_sectors = 0;

    if (self->priv->cdtext_packs) {
        g_slist_free_full(self->priv->cdtext_packs, (GDestroyNotify)g_free);
        self->priv->cdtext_packs = NULL;
    }
    for (guint i = 0; i < G_N_ELEMENTS(self->priv->num_cdtext_packs); i++) {
        self->priv->num_cdtext_packs[i] = 0;
    }
}

static void cdemu_device_clear_blank_settings (CdemuDevice *self)
{
    g_free(self->priv->blank_filename);
    self->priv->blank_filename = NULL;

    g_free(self->priv->blank_writer_id);
    self->priv->blank_writer_id = NULL;

    if (self->priv->blank_writer_parameters) {
        g_hash_table_unref(self->priv->blank_writer_parameters);
        self->priv->blank_writer_parameters = NULL;
    }
}

/* Creates the image writer and an empty, writable disc, using the stored
 * blank disc settings. Used both when creating a blank disc and when
 * blanking a rewritable one. */
static gboolean cdemu_device_setup_blank_disc (CdemuDevice *self, GError **error)
{
    gint medium_type = self->priv->blank_medium_type;

    /* Create writer and attach our context to it */
    self->priv->image_writer = mirage_create_writer(self->priv->blank_writer_id, error);
    if (!self->priv->image_writer) {
        return FALSE;
    }
    mirage_contextual_set_context(MIRAGE_CONTEXTUAL(self->priv->image_writer), self->priv->mirage_context);

    /* Create blank disc */
    self->priv->disc = g_object_new(MIRAGE_TYPE_DISC, NULL);
    mirage_contextual_set_context(MIRAGE_CONTEXTUAL(self->priv->disc), self->priv->mirage_context);

    /* Set filenames */
    mirage_disc_set_filename(self->priv->disc, self->priv->blank_filename);

    self->priv->recordable_disc = TRUE;
    self->priv->rewritable_disc = (self->priv->blank_profile_index == ProfileIndex_CDRW);
    self->priv->disc_closed = FALSE;

    mirage_disc_set_medium_type(self->priv->disc, medium_type);
    if (medium_type == MIRAGE_MEDIUM_CD) {
        self->priv->medium_leadin = -11077;
        mirage_disc_layout_set_start_sector(self->priv->disc, -150);
    } else {
        self->priv->medium_leadin = 0;
        mirage_disc_layout_set_start_sector(self->priv->disc, 0);
    }

    /* Initialize image writer with this disc */
    if (!mirage_writer_open_image(self->priv->image_writer, self->priv->disc, self->priv->blank_writer_parameters, error)) {
        cdemu_device_release_disc(self);
        return FALSE;
    }

    self->priv->num_written_sectors = 0;

    self->priv->open_session = NULL;
    self->priv->open_track = NULL;

    /* Loading succeeded */
    self->priv->loaded = TRUE;

    /* Set profile */
    cdemu_device_set_profile(self, self->priv->blank_profile_index);

    return TRUE;
}


/**********************************************************************\
 *                         Create (blank) disc                        *
\**********************************************************************/
static gboolean cdemu_device_create_blank_disc_private (CdemuDevice *self, const gchar *filename, GVariant *options, GError **error)
{
    const gchar *writer_id = NULL;
    gint medium_type = MIRAGE_MEDIUM_CD;
    gint medium_capacity = 80 * 60 * 75; /* 80 min */
    ProfileIndex profile_index = ProfileIndex_CDR;

    /* Well, we won't do anything if we're already loaded */
    if (self->priv->loaded) {
        CDEMU_DEBUG(self, DAEMON_DEBUG_MMC, "%s: device already loaded", __debug__);
        g_set_error(error, CDEMU_ERROR, CDEMU_ERROR_ALREADY_LOADED, Q_("Device is already loaded!"));
        return FALSE;
    }

    /* Extract and parse some of options */
    GHashTable *writer_parameters = g_hash_table_new_full(g_str_hash, g_str_equal, (GDestroyNotify)g_free, (GDestroyNotify)g_variant_unref);

    for (guint i = 0; i < g_variant_n_children(options); i++) {
        gchar *key;
        GVariant *value;

        g_variant_get_child(options, i, "{sv}", &key, &value);

        if (!g_ascii_strcasecmp(key, "writer-id")) {
            writer_id = g_variant_get_string(value, NULL);
        } else if (!g_ascii_strcasecmp(key, "medium-type")) {
            const gchar *medium_string = g_variant_get_string(value, NULL);
            if (!g_ascii_strcasecmp(medium_string, "cdr74")) {
                /* 74-minute CD-R (650 MB) */
                medium_type = MIRAGE_MEDIUM_CD;
                medium_capacity = 74 * 60 * 75;
                profile_index = ProfileIndex_CDR;
            } else if (!g_ascii_strcasecmp(medium_string, "cdr80")) {
                /* 80-minute CD-R (700 MB) */
                medium_type = MIRAGE_MEDIUM_CD;
                medium_capacity = 80 * 60 * 75;
                profile_index = ProfileIndex_CDR;
            } else if (!g_ascii_strcasecmp(medium_string, "cdr90")) {
                /* 90-minute CD-R (800 MB) */
                medium_type = MIRAGE_MEDIUM_CD;
                medium_capacity = 90 * 60 * 75;
                profile_index = ProfileIndex_CDR;
            } else if (!g_ascii_strcasecmp(medium_string, "cdr99")) {
                /* 99-minute CD-R (900 MB) */
                medium_type = MIRAGE_MEDIUM_CD;
                medium_capacity = 99 * 60 * 75;
                profile_index = ProfileIndex_CDR;
            } else if (!g_ascii_strcasecmp(medium_string, "cdrw74")) {
                /* 74-minute CD-RW (650 MB) */
                medium_type = MIRAGE_MEDIUM_CD;
                medium_capacity = 74 * 60 * 75;
                profile_index = ProfileIndex_CDRW;
            } else if (!g_ascii_strcasecmp(medium_string, "cdrw80")) {
                /* 80-minute CD-RW (700 MB) */
                medium_type = MIRAGE_MEDIUM_CD;
                medium_capacity = 80 * 60 * 75;
                profile_index = ProfileIndex_CDRW;
            } else if (!g_ascii_strcasecmp(medium_string, "dvd+r")) {
                /* DVD+R Single-Layer */
                medium_type = MIRAGE_MEDIUM_DVD;
                medium_capacity = 2295104;
                profile_index = ProfileIndex_DVDPLUSR;
            } else if (!g_ascii_strcasecmp(medium_string, "bdr")) {
                /* BD-R Single-Layer */
                medium_type = MIRAGE_MEDIUM_BD;
                medium_capacity = 12219392;
                profile_index = ProfileIndex_BDR_SRM;
            } else {
                g_set_error(error, CDEMU_ERROR, CDEMU_ERROR_INVALID_ARGUMENT, Q_("Invalid medium type '%s'!"), medium_string);
                g_free(key);
                g_variant_unref(value);
                g_hash_table_unref(writer_parameters);
                return FALSE;
            }
        } else if (g_str_has_prefix(key, "writer.")) {
            /* Create a copy of key and ref the value, because of the
             * generic cleanup below. */
            g_hash_table_insert(writer_parameters, g_strdup(key), g_variant_ref(value));
        }

        g_free(key);
        g_variant_unref(value);
    }

    /* Image writer ID must be provided in parameters */
    if (!writer_id) {
        CDEMU_DEBUG(self, DAEMON_DEBUG_WARNING, "%s: no image writer ID provided in parameters!", __debug__);
        g_set_error(error, CDEMU_ERROR, CDEMU_ERROR_DAEMON_ERROR, Q_("no image writer ID provided in parameters!"));
        g_hash_table_unref(writer_parameters);
        return FALSE;
    }

    /* Store the settings; these are needed to re-create the disc when
     * a rewritable disc is blanked */
    cdemu_device_clear_blank_settings(self);
    self->priv->blank_filename = g_strdup(filename);
    self->priv->blank_writer_id = g_strdup(writer_id);
    self->priv->blank_writer_parameters = writer_parameters; /* Take over the reference */
    self->priv->blank_medium_type = medium_type;
    self->priv->blank_profile_index = profile_index;
    self->priv->medium_capacity = medium_capacity;

    /* Create the writer and the disc */
    if (!cdemu_device_setup_blank_disc(self, error)) {
        cdemu_device_clear_blank_settings(self);
        return FALSE;
    }

    /* Set default recording mode */
    cdemu_device_recording_set_mode(self, 1); /* TAO */

    /* Signal event */
    self->priv->media_event = MEDIA_EVENT_NEW_MEDIA;
    self->priv->media_event_no_unit_attention = FALSE;

    /* Send notification */
    g_signal_emit_by_name(self, "status-changed", NULL);

    return TRUE;
}


gboolean cdemu_device_create_blank_disc (CdemuDevice *self, const gchar *filename, GVariant *options, GError **error)
{
    gboolean succeeded = TRUE;

    /* Create */
    g_mutex_lock(self->priv->device_mutex);
    succeeded = cdemu_device_create_blank_disc_private(self, filename, options, error);
    g_mutex_unlock(self->priv->device_mutex);

    return succeeded;
}


/**********************************************************************\
 *                       Blank (rewritable) disc                      *
\**********************************************************************/
/* Erases the rewritable disc by discarding the current disc (and all
 * recording state), and re-creating an empty one with the settings that
 * were used to create the blank disc in the first place. The image file(s)
 * written so far are left on the filesystem; they are overwritten when
 * the disc is recorded again. */
gboolean cdemu_device_blank_disc_private (CdemuDevice *self, GError **error)
{
    if (!self->priv->loaded || !self->priv->rewritable_disc || !self->priv->blank_writer_id) {
        g_set_error(error, CDEMU_ERROR, CDEMU_ERROR_DAEMON_ERROR, Q_("Disc is not rewritable!"));
        return FALSE;
    }

    CDEMU_DEBUG(self, DAEMON_DEBUG_RECORDING, "%s: blanking rewritable disc", __debug__);

    /* Discard current disc and recording state */
    cdemu_device_release_disc(self);
    self->priv->loaded = FALSE;

    /* Re-create empty disc */
    if (!cdemu_device_setup_blank_disc(self, error)) {
        /* We failed to re-create the disc; the best we can do is to act
         * as if the medium was removed */
        CDEMU_DEBUG(self, DAEMON_DEBUG_WARNING, "%s: failed to re-create blank disc!", __debug__);
        cdemu_device_clear_blank_settings(self);
        self->priv->media_event = MEDIA_EVENT_MEDIA_REMOVAL;
        cdemu_device_set_profile(self, ProfileIndex_NONE);
        g_signal_emit_by_name(self, "status-changed", NULL);
        return FALSE;
    }

    /* Send notification */
    g_signal_emit_by_name(self, "status-changed", NULL);

    return TRUE;
}


/**********************************************************************\
 *                              Unload disc                           *
\**********************************************************************/
gboolean cdemu_device_unload_disc_private (CdemuDevice *self, GError **error)
{
    /* Check if the door is locked */
    if (self->priv->locked) {
        CDEMU_DEBUG(self, DAEMON_DEBUG_MMC, "%s: device is locked", __debug__);
        g_set_error(error, CDEMU_ERROR, CDEMU_ERROR_DEVICE_LOCKED, Q_("Device is locked!"));
        return FALSE;
    }

    /* Unload only if we're loaded */
    if (self->priv->loaded) {
        /* Delete disc and clear burning emulation stuff */
        cdemu_device_release_disc(self);
        cdemu_device_clear_blank_settings(self);

        /* We're not loaded anymore, and media got changed */
        self->priv->loaded = FALSE;
        self->priv->media_event = MEDIA_EVENT_MEDIA_REMOVAL;

        /* Current profile: None */
        cdemu_device_set_profile(self, ProfileIndex_NONE);

        /* Send notification */
        g_signal_emit_by_name(self, "status-changed", NULL);
    }

    return TRUE;
}

gboolean cdemu_device_unload_disc (CdemuDevice *self, GError **error)
{
    g_mutex_lock(self->priv->device_mutex);

    /* This call is the equivalent of the user pressing the mechanical
     * switch on the logical unit to eject the disc, so it needs to
     * generate the media eject request event. The actual unload will
     * likely not happen at this point, due to device being locked;
     * instead, HAL/udev/udisksd2 may pick up the request, unlock the
     * device, and proceed with ejection again... */
    self->priv->media_event = MEDIA_EVENT_EJECTREQUEST;

    /* Attempt the actual unload */
    cdemu_device_unload_disc_private(self, error);

    g_mutex_unlock(self->priv->device_mutex);

    /* Ignore the command's return value to avoid bothering the clients
     * with errors when device is most likely locked, and will be
     * unloaded by HAL/udev/udisksd2 upon reception of the above-set
     * eject request event ...*/
    return TRUE;
}
