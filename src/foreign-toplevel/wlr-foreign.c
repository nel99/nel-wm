// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <scenefx/types/wlr_scene.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/util/log.h>
#include "common/macros.h"
#include "labwc.h"
#include "view.h"
#include "foreign-toplevel-internal.h"

/* wlr signals */
static void
handle_request_minimize(struct wl_listener *listener, void *data)
{
	struct foreign_toplevel *toplevel = wl_container_of(
		listener, toplevel, wlr_toplevel.on.request_minimize);
	struct wlr_foreign_toplevel_handle_v1_minimized_event *event = data;

	foreign_request_minimize(toplevel, event->minimized);
}

static void
handle_request_maximize(struct wl_listener *listener, void *data)
{
	struct foreign_toplevel *toplevel = wl_container_of(
		listener, toplevel, wlr_toplevel.on.request_maximize);
	struct wlr_foreign_toplevel_handle_v1_maximized_event *event = data;

	foreign_request_maximize(toplevel,
		event->maximized ? VIEW_AXIS_BOTH : VIEW_AXIS_NONE);
}

static void
handle_request_fullscreen(struct wl_listener *listener, void *data)
{
	struct foreign_toplevel *toplevel = wl_container_of(
		listener, toplevel, wlr_toplevel.on.request_fullscreen);
	struct wlr_foreign_toplevel_handle_v1_fullscreen_event *event = data;

	/* TODO: This ignores event->output */
	foreign_request_fullscreen(toplevel, event->fullscreen);
}

static void
handle_request_activate(struct wl_listener *listener, void *data)
{
	struct foreign_toplevel *toplevel = wl_container_of(
		listener, toplevel, wlr_toplevel.on.request_activate);

	/* In a multi-seat world we would select seat based on event->seat here. */
	foreign_request_activate(toplevel);
}

static void
handle_request_close(struct wl_listener *listener, void *data)
{
	struct foreign_toplevel *toplevel = wl_container_of(
		listener, toplevel, wlr_toplevel.on.request_close);

	foreign_request_close(toplevel);
}

static struct wlr_scene_node *
nodo_de_superficie(struct wlr_scene_tree *tree, struct wlr_surface *surface)
{
	struct wlr_scene_node *hijo;
	wl_list_for_each(hijo, &tree->children, link) {
		if (hijo->type == WLR_SCENE_NODE_BUFFER) {
			struct wlr_scene_surface *ss =
				wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(hijo));
			if (ss && ss->surface == surface) {
				return hijo;
			}
		} else if (hijo->type == WLR_SCENE_NODE_TREE) {
			struct wlr_scene_node *n =
				nodo_de_superficie(wlr_scene_tree_from_node(hijo), surface);
			if (n) {
				return n;
			}
		}
	}
	return NULL;
}

/*
 * Nel WM: the taskbar tells where it draws the button of this window (rectangle relative to one of its
 * surfaces). Convert it to layout coordinates with the scene node of that surface: minimize animates
 * into it (nel-anim.c). An empty rectangle means «no button» (the taskbar hid it).
 */
static void
handle_set_rectangle(struct wl_listener *listener, void *data)
{
	struct foreign_toplevel *toplevel = wl_container_of(
		listener, toplevel, wlr_toplevel.on.set_rectangle);
	struct wlr_foreign_toplevel_handle_v1_set_rectangle_event *event = data;
	struct view *view = toplevel->view;
	view->nel_icono = (struct wlr_box){ 0 };
	if (!event->surface || event->width <= 0 || event->height <= 0) {
		return;
	}
	/* the scene buffer of that surface: search the scene (only when the taskbar changes) */
	struct wlr_scene_node *nodo = view->server->scene
		? nodo_de_superficie(&view->server->scene->tree, event->surface) : NULL;
	int lx, ly;
	if (!nodo || !wlr_scene_node_coords(nodo, &lx, &ly)) {
		return;
	}
	view->nel_icono = (struct wlr_box){ lx + event->x, ly + event->y, event->width, event->height };
	wlr_log(WLR_DEBUG, "nel: icono de «%s» en %d,%d %dx%d", view_get_string_prop(view, "app_id"),
		view->nel_icono.x, view->nel_icono.y, view->nel_icono.width, view->nel_icono.height);
}

static void
handle_handle_destroy(struct wl_listener *listener, void *data)
{
	struct wlr_foreign_toplevel *wlr_toplevel =
		wl_container_of(listener, wlr_toplevel, on.handle_destroy);

	/* Client side requests */
	wl_list_remove(&wlr_toplevel->on.request_maximize.link);
	wl_list_remove(&wlr_toplevel->on.request_minimize.link);
	wl_list_remove(&wlr_toplevel->on.request_fullscreen.link);
	wl_list_remove(&wlr_toplevel->on.request_activate.link);
	wl_list_remove(&wlr_toplevel->on.request_close.link);
	wl_list_remove(&wlr_toplevel->on.set_rectangle.link);
	wl_list_remove(&wlr_toplevel->on.handle_destroy.link);
	wlr_toplevel->handle = NULL;
}

/* Compositor signals */
static void
handle_new_app_id(struct wl_listener *listener, void *data)
{
	struct foreign_toplevel *toplevel =
		wl_container_of(listener, toplevel, wlr_toplevel.on_view.new_app_id);
	assert(toplevel->wlr_toplevel.handle);

	const char *app_id = view_get_string_prop(toplevel->view, "app_id");
	const char *wlr_app_id = toplevel->wlr_toplevel.handle->app_id;
	if (app_id && wlr_app_id && !strcmp(app_id, wlr_app_id)) {
		/* Don't send app_id if they are the same */
		return;
	}
	wlr_foreign_toplevel_handle_v1_set_app_id(toplevel->wlr_toplevel.handle, app_id);
}

static void
handle_new_title(struct wl_listener *listener, void *data)
{
	struct foreign_toplevel *toplevel =
		wl_container_of(listener, toplevel, wlr_toplevel.on_view.new_title);
	assert(toplevel->wlr_toplevel.handle);

	const char *title = view_get_string_prop(toplevel->view, "title");
	const char *wlr_title = toplevel->wlr_toplevel.handle->title;
	if (title && wlr_title && !strcmp(title, wlr_title)) {
		/* Don't send title if they are the same */
		return;
	}
	wlr_foreign_toplevel_handle_v1_set_title(toplevel->wlr_toplevel.handle, title);
}

static void
handle_new_outputs(struct wl_listener *listener, void *data)
{
	struct foreign_toplevel *toplevel =
		wl_container_of(listener, toplevel, wlr_toplevel.on_view.new_outputs);
	assert(toplevel->wlr_toplevel.handle);

	/*
	 * Loop over all outputs and notify foreign_toplevel clients about changes.
	 * wlr_foreign_toplevel_handle_v1_output_xxx() keeps track of the active
	 * outputs internally and merges the events. It also listens to output
	 * destroy events so its fine to just relay the current state and let
	 * wlr_foreign_toplevel handle the rest.
	 */
	struct output *output;
	wl_list_for_each(output, &toplevel->view->server->outputs, link) {
		if (view_on_output(toplevel->view, output)) {
			wlr_foreign_toplevel_handle_v1_output_enter(
				toplevel->wlr_toplevel.handle, output->wlr_output);
		} else {
			wlr_foreign_toplevel_handle_v1_output_leave(
				toplevel->wlr_toplevel.handle, output->wlr_output);
		}
	}
}

static void
handle_maximized(struct wl_listener *listener, void *data)
{
	struct foreign_toplevel *toplevel =
		wl_container_of(listener, toplevel, wlr_toplevel.on_view.maximized);
	assert(toplevel->wlr_toplevel.handle);

	wlr_foreign_toplevel_handle_v1_set_maximized(
		toplevel->wlr_toplevel.handle,
		toplevel->view->maximized == VIEW_AXIS_BOTH);
}

static void
handle_minimized(struct wl_listener *listener, void *data)
{
	struct foreign_toplevel *toplevel =
		wl_container_of(listener, toplevel, wlr_toplevel.on_view.minimized);
	assert(toplevel->wlr_toplevel.handle);

	wlr_foreign_toplevel_handle_v1_set_minimized(
		toplevel->wlr_toplevel.handle, toplevel->view->minimized);
}

static void
handle_fullscreened(struct wl_listener *listener, void *data)
{
	struct foreign_toplevel *toplevel =
		wl_container_of(listener, toplevel, wlr_toplevel.on_view.fullscreened);
	assert(toplevel->wlr_toplevel.handle);

	wlr_foreign_toplevel_handle_v1_set_fullscreen(
		toplevel->wlr_toplevel.handle, toplevel->view->fullscreen);
}

static void
handle_activated(struct wl_listener *listener, void *data)
{
	struct foreign_toplevel *toplevel =
		wl_container_of(listener, toplevel, wlr_toplevel.on_view.activated);
	assert(toplevel->wlr_toplevel.handle);

	bool *activated = data;
	wlr_foreign_toplevel_handle_v1_set_activated(
		toplevel->wlr_toplevel.handle, *activated);
}

/* Internal signals */
static void
handle_toplevel_parent(struct wl_listener *listener, void *data)
{
	struct wlr_foreign_toplevel *wlr_toplevel = wl_container_of(
		listener, wlr_toplevel, on_foreign_toplevel.toplevel_parent);
	struct foreign_toplevel *parent = data;

	assert(wlr_toplevel->handle);

	/* The wlroots wlr-foreign-toplevel impl ensures parent is reset to NULL on destroy */
	wlr_foreign_toplevel_handle_v1_set_parent(wlr_toplevel->handle, parent
		? parent->wlr_toplevel.handle
		: NULL);
}

static void
handle_toplevel_destroy(struct wl_listener *listener, void *data)
{
	struct wlr_foreign_toplevel *wlr_toplevel = wl_container_of(
		listener, wlr_toplevel, on_foreign_toplevel.toplevel_destroy);

	assert(wlr_toplevel->handle);
	wlr_foreign_toplevel_handle_v1_destroy(wlr_toplevel->handle);

	/* Compositor side state changes */
	wl_list_remove(&wlr_toplevel->on_view.new_app_id.link);
	wl_list_remove(&wlr_toplevel->on_view.new_title.link);
	wl_list_remove(&wlr_toplevel->on_view.new_outputs.link);
	wl_list_remove(&wlr_toplevel->on_view.maximized.link);
	wl_list_remove(&wlr_toplevel->on_view.minimized.link);
	wl_list_remove(&wlr_toplevel->on_view.fullscreened.link);
	wl_list_remove(&wlr_toplevel->on_view.activated.link);

	/* Internal signals */
	wl_list_remove(&wlr_toplevel->on_foreign_toplevel.toplevel_parent.link);
	wl_list_remove(&wlr_toplevel->on_foreign_toplevel.toplevel_destroy.link);
}

/* Internal API */
void
wlr_foreign_toplevel_init(struct foreign_toplevel *toplevel)
{
	struct wlr_foreign_toplevel *wlr_toplevel = &toplevel->wlr_toplevel;
	struct view *view = toplevel->view;

	assert(view->server->foreign_toplevel_manager);

	wlr_toplevel->handle = wlr_foreign_toplevel_handle_v1_create(
		view->server->foreign_toplevel_manager);
	if (!wlr_toplevel->handle) {
		wlr_log(WLR_ERROR, "cannot create wlr foreign toplevel handle for (%s)",
			view_get_string_prop(view, "title"));
		return;
	}

	/* These states may be set before the initial map */
	handle_new_app_id(&wlr_toplevel->on_view.new_app_id, NULL);
	handle_new_title(&wlr_toplevel->on_view.new_title, NULL);
	handle_maximized(&wlr_toplevel->on_view.maximized, NULL);
	handle_fullscreened(&wlr_toplevel->on_view.fullscreened, NULL);
	handle_new_outputs(&wlr_toplevel->on_view.new_outputs, NULL);

	/* Client side requests */
	CONNECT_SIGNAL(wlr_toplevel->handle, &wlr_toplevel->on, request_maximize);
	CONNECT_SIGNAL(wlr_toplevel->handle, &wlr_toplevel->on, request_minimize);
	CONNECT_SIGNAL(wlr_toplevel->handle, &wlr_toplevel->on, request_fullscreen);
	CONNECT_SIGNAL(wlr_toplevel->handle, &wlr_toplevel->on, request_activate);
	CONNECT_SIGNAL(wlr_toplevel->handle, &wlr_toplevel->on, request_close);
	CONNECT_SIGNAL(wlr_toplevel->handle, &wlr_toplevel->on, set_rectangle);
	wlr_toplevel->on.handle_destroy.notify = handle_handle_destroy;
	wl_signal_add(&wlr_toplevel->handle->events.destroy, &wlr_toplevel->on.handle_destroy);

	/* Compositor side state changes */
	CONNECT_SIGNAL(view, &wlr_toplevel->on_view, new_app_id);
	CONNECT_SIGNAL(view, &wlr_toplevel->on_view, new_title);
	CONNECT_SIGNAL(view, &wlr_toplevel->on_view, new_outputs);
	CONNECT_SIGNAL(view, &wlr_toplevel->on_view, maximized);
	CONNECT_SIGNAL(view, &wlr_toplevel->on_view, minimized);
	CONNECT_SIGNAL(view, &wlr_toplevel->on_view, fullscreened);
	CONNECT_SIGNAL(view, &wlr_toplevel->on_view, activated);

	/* Internal signals */
	CONNECT_SIGNAL(toplevel, &wlr_toplevel->on_foreign_toplevel, toplevel_parent);
	CONNECT_SIGNAL(toplevel, &wlr_toplevel->on_foreign_toplevel, toplevel_destroy);
}
