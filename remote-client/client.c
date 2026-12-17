/* The program emacs-remote-client: the client of a remote display session.

Copyright (C) 2026 Free Software Foundation, Inc.

This file is part of GNU Emacs.

GNU Emacs is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or (at
your option) any later version.

GNU Emacs is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with GNU Emacs.  If not, see <https://www.gnu.org/licenses/>.  */

/* Usage: emacs-remote-client [OPTIONS] SOCKET
	  emacs-remote-client [OPTIONS] --ssh HOST
	  emacs-remote-client --relay [--listen=SPEC] SOCKET

   options.c has the options and their help ("emacs-remote-client
   --help").  doc/man/emacs-remote-client.1 has the same options.

   The program connects to the Unix-domain socket SOCKET of a session,
   and shows each frame of the session in a window.  When the user
   asks to close a window, the program asks the server to close its
   frame, and the server decides, as Emacs does for a window of X.  The
   program stops when the connection ends and the program has no
   window, or when the user asks to close a window while the program
   has no connection.  It also stops, and closes its windows, when an
   end-session message comes: then the session ended, or does not
   exist, so the program does not connect again.

   When the connection ends, or no bytes come from the server for MS
   milliseconds, the program keeps its windows and connects to SOCKET
   again.  The title of each window shows the loss until the server
   sends bytes on the new connection.  The program drops the input of
   the user while it has no connection.  The default of MS is
   RC_LINK_DEFAULT_TIMEOUT.  A slow network can need a larger value.

   With --render-to=FILE.png, the program opens no window.  It reads
   the messages until the server closes the connection.  Then it
   writes the first root frame that the server defined to FILE.png,
   with its visible child frames on it, and stops.  This mode needs no display, so a test can use
   it.

   With --ssh HOST, the program starts a new session on HOST through
   SSH, and connects to it through the relay of relay.h: see
   bootstrap.h and direct.h.  PROGRAM is the SSH program, "ssh" by
   default.  The Emacs server on HOST must run.  The relay listens at
   the place of the listen spec SPEC of listenspec.h, or on the server
   address of SSH by default.  The program connects to the relay at
   ADDRESS, or by default at the host name that "ssh -G HOST" gives.
   With --session=NAME, the program resumes the open session NAME on
   HOST, and does not start a new session.  NAME has letters, digits,
   and "-" characters, as sshargs.h says.  With
   --remote-program=PROGRAM, PROGRAM is the relay on HOST, and with
   --remote-emacsclient=PROGRAM, PROGRAM is the emacsclient of HOST.
   By default, the SSH shell of HOST finds "emacs-remote-client" and
   "emacsclient" in its PATH, which can be different from the PATH of
   an interactive shell.

   With --relay, the program is the relay of relay.h for the session
   socket SOCKET.  It opens no window.  It listens at the place of the
   listen spec SPEC of listenspec.h.  With no --listen, it listens on
   the server address of $SSH_CONNECTION, which SSH sets.

   The exit status is 0 on success, and 1 on an error.  An end-session
   message for a session that does not exist is an error.  */

#include <config.h>

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <glib-unix.h>
#include <gtk/gtk.h>

#include "bootstrap.h"
#include "compose.h"
#include "connector.h"
#include "direct.h"
#include "ending.h"
#include "fonts.h"
#include "fontstore.h"
#include "hashcache.h"
#include "hashfonts.h"
#include "link.h"
#include "rdchunk.h"
#include "listenspec.h"
#include "options.h"
#include "progname.h"
#include "backoff.h"
#include "reader.h"
#include "relay.h"
#include "render.h"
#include "sshargs.h"
#include "stack.h"
#include "stream.h"
#include "unixsocket.h"
#include "view.h"

/* The size of each read from the stream.  After a read of this size,
   the stream holds no buffered bytes, so read_input needs no check of
   rc_stream_buffered_p.  */
enum { READ_SIZE = 65536 };
static_assert ((int) READ_SIZE >= (int) RC_STREAM_RECORD_SIZE,
	       "a read must take all the bytes of a stream");

/* The results of one read from the connection.  */
enum read_result
  {
    /* The reader got the bytes.  */
    READ_MORE,
    /* No bytes are ready now.  */
    READ_WAIT,
    /* The server closed the connection.  */
    READ_END,
    /* The read or the stream has an error.  */
    READ_ERROR,
    /* An end-session message came, and the program stops.  */
    READ_SESSION_END,
  };

/* The state of the writes of a connection.  */
enum write_state
  {
    /* Each write worked.  */
    WRITE_OK,
    /* A write failed because the server closed the connection.  The
       bytes that the server sent before its close can still come.  */
    WRITE_CLOSED,
    /* A write failed for another cause, for example the timeout of the
       write.  */
    WRITE_FAILED,
  };

/* The options of the command line.  PNG is the file of --render-to,
   or NULL.  HOST is the host of --ssh, or NULL; then SOCKET is the
   session socket.  SSH is the program of --ssh-command.  LISTEN is
   the spec of --listen, if HAS_LISTEN.  CONNECT is the address of
   --connect, or NULL.  SESSION is the name of --session, or NULL.
   REMOTE_PROGRAM and REMOTE_EMACSCLIENT are the programs of
   --remote-program and --remote-emacsclient, or NULL.  */
struct options
{
  const char *png;
  int64_t timeout;
  const char *ssh;
  const char *host;
  const char *socket;
  bool has_listen;
  struct rc_listen_spec listen;
  const char *connect;
  const char *session;
  const char *remote_program;
  const char *remote_emacsclient;
};

/* The state of the mode --render-to.  */
struct png_mode
{
  struct rc_renderer *renderer;
  /* The places of the frames.  */
  struct rc_stack *stack;
  /* The frame of the first define-frame message of a root, if
     HAVE_FIRST.  */
  uint32_t first_frame;
  bool have_first;
};

/* A connection of the mode with windows: its stream, the source of
   the GTK main loop that reads the socket of the stream, the reader of its
   messages, and its liveness.  HEARD is true after the first bytes
   from the server.  WRITES is not WRITE_OK after a failed write.  A
   write can come from a function that the reader calls, so the write
   does not close the connection.  read_input or tick_link closes it
   later.  */
struct connection
{
  struct rc_stream *stream;
  guint watch;
  struct rc_reader *reader;
  struct rc_link link;
  bool heard;
  enum write_state writes;
};

/* The state of the mode with windows.  CONNECTOR connects to the
   session again, and TIMEOUT is the timeout of a connection.  CONNECTION is
   NULL while the program waits to connect again.  TICK is the timer of
   the liveness, and RETRY is the timer of the next connect, or 0.
   STORE keeps the font files that the server sends.  */
struct window_mode
{
  struct rc_renderer *renderer;
  struct rc_font_store *store;
  struct rc_view *view;
  struct rc_connector connector;
  int64_t timeout;
  struct connection *connection;
  struct rc_backoff backoff;
  guint tick;
  guint retry;
  /* True if the last connection had an error.  */
  bool failed;
  /* True after an end-session message.  END_REASON is its reason, an
     enum rd_end_reason value.  */
  bool ended;
  uint8_t end_reason;
  /* The clipboard text that comes from the server, the clipboard text
     that goes to it, and the last text that went between the client and
     the server, or NULL.  The client does not send that text back.
     CLIPBOARD_WATCH sends the next message of CLIPBOARD_OUT when the
     socket has room, or is 0.  Thus the program draws and reads input
     between the messages of a large text.  The write of one message
     can still wait if the room is less than the message.  */
  struct rd_chunks clipboard;
  struct rd_chunk_queue clipboard_out;
  guint clipboard_watch;
  char *clipboard_text;
  /* The entries of the popup menu that has no show-menu message
     yet.  */
  struct rc_menu_model menus;
};

static struct options parse_options (int, char **);
static const char *remote_program (const char *);
static struct rc_stream *open_session (const struct options *,
				       struct rc_connector *,
				       struct rc_direct **);
static struct rc_stream *open_ssh_session (const struct options *,
					   struct rc_connector *,
					   struct rc_direct **);
static const char *relay_address (const struct options *,
				  char[RC_SSH_HOSTNAME_SIZE]);
static struct rc_font_source client_fonts (struct rc_font_store *);
static char *cache_file_name (const char *);
static void warn_fallback (const struct rc_font_key *);
static int render_to_file (struct rc_renderer *, struct rc_stream *,
			   const char *);
static void record_first_frame (void *, const struct rd_message *);
static cairo_surface_t *compose_root (struct png_mode *);
static int show_frames (struct rc_renderer *, struct rc_font_store *,
			struct rc_stream *, struct rc_connector, int64_t);
static struct rc_stream *connect_socket (void *);
static void open_connection (struct window_mode *, struct rc_stream *);
static void reset_connection_state (struct window_mode *);
static void lose_connection (struct window_mode *, bool);
static void end_session (struct window_mode *);
static int exit_status (const struct window_mode *);
static enum read_result read_session (struct window_mode *);
static void close_connection (struct window_mode *);
static void schedule_retry (struct window_mode *);
static gboolean retry_connect (gpointer);
static gboolean tick_link (gpointer);
static void network_changed (GNetworkMonitor *, gboolean, gpointer);
static void show_message (void *, const struct rd_message *);
static void want_font (struct window_mode *, const struct rd_define_font *);
static void receive_font (struct window_mode *,
			  const struct rd_font_data *);
static void receive_clipboard (struct window_mode *,
			       const struct rd_message *);
static void show_menu (struct window_mode *, const struct rd_show_menu *);
static void hide_menu (struct window_mode *, const struct rd_hide_menu *);
static void note_end (struct window_mode *, const struct rd_end_session *);
static void clipboard_changed (void *, const char *);
static gboolean send_clipboard (gint, GIOCondition, gpointer);
static gboolean read_input (gint, GIOCondition, gpointer);
static void note_input (struct window_mode *);
static void close_frame (void *, uint32_t);
static void send_message (void *, const struct rd_message *);
static void send_on (struct connection *, const struct rd_message *,
		     int64_t);
static enum write_state write_all (struct rc_stream *,
				   const unsigned char *, size_t,
		       int64_t);
static enum read_result read_chunk (struct rc_reader *, struct rc_stream *);
static int64_t now_ms (void);
static int relay_main (int, char **);
static bool option_text_p (const char *);
static const struct rc_option *find_option (const char *, const char **);
static void print_help (void);
static void print_version (void);
static void finish_output (void);
static void usage_error (const char *, ...)
  __attribute__ ((format (printf, 1, 2), noreturn));

int
main (int argc, char **argv)
{
  const char *value = NULL;
  const struct rc_option *first
    = argc > 1 ? rc_option_find (argv[1], &value) : NULL;
  if (first && first->id == RC_OPTION_RELAY)
    return relay_main (argc, argv);
  struct options options = parse_options (argc, argv);
  struct rc_connector connector;
  struct rc_direct *direct = NULL;
  struct rc_stream *stream = open_session (&options, &connector, &direct);
  if (!stream)
    {
      rc_direct_free (direct);
      return 1;
    }
  char *fonts_directory = cache_file_name ("fonts");
  struct rc_font_store *store = rc_font_store_new (fonts_directory);
  g_free (fonts_directory);
  struct rc_font_source fonts = client_fonts (store);
  struct rc_renderer *renderer = rc_renderer_new (fonts);
  int status;
  if (options.png)
    status = render_to_file (renderer, stream, options.png);
  else
    {
      gtk_init (&argc, &argv);
      status = show_frames (renderer, store, stream, connector,
			    options.timeout);
    }
  rc_renderer_free (renderer);
  rc_font_source_free (fonts);
  rc_font_store_free (store);
  rc_direct_free (direct);
  return status;
}

/* Run the relay of the command line "--relay [--listen=SPEC] SOCKET"
   in ARGV with ARGC arguments.  Return the exit status.  */
static int
relay_main (int argc, char **argv)
{
  const char *value = NULL;
  const struct rc_option *option
    = argc == 4 ? rc_option_find (argv[2], &value) : NULL;
  bool listen = option && option->id == RC_OPTION_LISTEN;
  if (argc != 3 + listen || option_text_p (argv[argc - 1]))
    usage_error ("--relay needs [--listen=SPEC] SOCKET");
  struct rc_listen_spec spec;
  const char *connection = getenv ("SSH_CONNECTION");
  if (listen && !rc_listen_spec_parse (value, &spec))
    {
      fprintf (stderr, RC_PROGRAM ": %s: not a listen spec\n", value);
      return 1;
    }
  if (!listen
      && !(connection && rc_listen_spec_from_connection (connection, &spec)))
    {
      fprintf (stderr, RC_PROGRAM ": no --listen, and no valid "
	       "SSH_CONNECTION\n");
      return 1;
    }
  return rc_relay_run (argv[argc - 1], &spec);
}

/* Return the options of the command line ARGV with ARGC arguments.
   Exit with a message if they are not valid.  */
static struct options
parse_options (int argc, char **argv)
{
  struct options options = { .timeout = RC_LINK_DEFAULT_TIMEOUT,
			     .ssh = "ssh" };
  int arg = 1;
  for (; arg < argc && option_text_p (argv[arg]); arg++)
    {
      const char *value = NULL;
      switch (find_option (argv[arg], &value)->id)
	{
	case RC_OPTION_HELP:
	  print_help ();
	  break;
	case RC_OPTION_VERSION:
	  print_version ();
	  break;
	case RC_OPTION_RENDER_TO:
	  options.png = value;
	  break;
	case RC_OPTION_TIMEOUT:
	  {
	    char *end;
	    options.timeout = strtoll (value, &end, 10);
	    if (*end || options.timeout < RC_LINK_PINGS_PER_TIMEOUT)
	      usage_error ("%s: not a valid timeout", value);
	  }
	  break;
	case RC_OPTION_SSH_COMMAND:
	  options.ssh = value;
	  break;
	case RC_OPTION_SSH:
	  if (arg + 1 == argc)
	    usage_error ("--ssh needs HOST");
	  options.host = argv[++arg];
	  break;
	case RC_OPTION_LISTEN:
	  options.has_listen = true;
	  if (!rc_listen_spec_parse (value, &options.listen))
	    {
	      fprintf (stderr, RC_PROGRAM ": %s: not a listen spec\n", value);
	      exit (1);
	    }
	  break;
	case RC_OPTION_CONNECT:
	  options.connect = value;
	  break;
	case RC_OPTION_SESSION:
	  options.session = value;
	  if (!rc_ssh_session_name_p (options.session))
	    {
	      fprintf (stderr, RC_PROGRAM ": %s: not a name of a session\n",
		       options.session);
	      exit (1);
	    }
	  break;
	case RC_OPTION_REMOTE_PROGRAM:
	  options.remote_program = remote_program (value);
	  break;
	case RC_OPTION_REMOTE_EMACSCLIENT:
	  options.remote_emacsclient = remote_program (value);
	  break;
	case RC_OPTION_RELAY:
	  usage_error ("--relay must be the first argument");
	  break;
	case RC_OPTION_COUNT:
	  break;
	}
    }
  if (options.host)
    {
      if (arg != argc)
	usage_error ("%s: --ssh takes no SOCKET", argv[arg]);
      if (options.png)
	usage_error ("--render-to is not valid with --ssh");
    }
  else
    {
      if (arg == argc)
	usage_error ("SOCKET or --ssh HOST is necessary");
      if (arg != argc - 1)
	usage_error ("%s: only one SOCKET is valid", argv[arg + 1]);
      if (options.has_listen || options.connect || options.session
	  || options.remote_program || options.remote_emacsclient)
	usage_error ("--listen, --connect, --session, --remote-program, "
		     "and --remote-emacsclient need --ssh");
    }
  options.socket = options.host ? NULL : argv[arg];
  return options;
}

/* Return VALUE if it can be the name of a program on the host
   (sshargs.h).  Else exit with a message.  */
static const char *
remote_program (const char *value)
{
  if (!rc_ssh_program_p (value))
    {
      fprintf (stderr, RC_PROGRAM ": %s: not a program\n", value);
      exit (1);
    }
  return value;
}

/* Connect to the session of OPTIONS, and return the stream, or NULL
   with a message.  Put the connector for later connections in
   *CONNECTOR.  With --ssh, put the direct connector in *DIRECT.  */
static struct rc_stream *
open_session (const struct options *options, struct rc_connector *connector,
	      struct rc_direct **direct)
{
  if (options->host)
    return open_ssh_session (options, connector, direct);
  *connector = (struct rc_connector) { connect_socket,
				       (void *) options->socket };
  int fd = rc_connect_unix (options->socket, true);
  return fd < 0 ? NULL : rc_stream_socket (fd);
}

/* Start a session on the host of OPTIONS through SSH, and return the
   first stream to its relay, or NULL with a message.  Put the direct
   connector in *CONNECTOR and in *DIRECT.  The address of the relay
   comes before the bootstrap, so an error there starts no session.  */
static struct rc_stream *
open_ssh_session (const struct options *options,
		  struct rc_connector *connector, struct rc_direct **direct)
{
  char hostname[RC_SSH_HOSTNAME_SIZE];
  const char *address = relay_address (options, hostname);
  if (!address)
    return NULL;
  struct rc_relay_line line;
  struct rc_ssh_remote remote =
    { .spec = options->has_listen ? &options->listen : NULL,
      .session = options->session,
      .relay = options->remote_program,
      .emacsclient = options->remote_emacsclient };
  if (!rc_bootstrap (options->ssh, options->host, &remote, &line))
    return NULL;
  *direct = rc_direct_new (address, &line);
  if (!*direct)
    {
      perror (RC_PROGRAM);
      return NULL;
    }
  *connector = (struct rc_connector) { rc_direct_connect, *direct };
  struct rc_stream *stream = rc_direct_connect (*direct);
  if (!stream)
    fprintf (stderr, RC_PROGRAM ": %s: cannot connect to the relay\n",
	     address);
  return stream;
}

/* Return the address of the relay of OPTIONS: the address of
   --connect, or else the host name of "ssh -G", which goes in
   HOSTNAME.  Return NULL with a message if "ssh -G" gives none.  */
static const char *
relay_address (const struct options *options,
	       char hostname[RC_SSH_HOSTNAME_SIZE])
{
  if (options->connect)
    return options->connect;
  return rc_bootstrap_hostname (options->ssh, options->host, hostname)
    ? hostname : NULL;
}

/* Return the font source of the client: the file of a font from
   STORE, or the font file with its hash from the font files of
   fontconfig.  Only a font whose file the server could not read gets
   the fallback font.  The server sends a file that the client does
   not have, so the client does not draw a font with the glyphs of
   another font.  */
static struct rc_font_source
client_fonts (struct rc_font_store *store)
{
  char **names = rc_font_file_names ();
  char *cache = cache_file_name ("font-hashes");
  struct rc_font_source hashed
    = rc_hash_font_source_new ((const char *const *) names,
			       g_strv_length (names), cache, rc_sha256_file,
			       NULL);
  g_strfreev (names);
  g_free (cache);
  struct rc_font_source local
    = rc_font_source_chain (hashed,
			    rc_unhashed_font_source
			    (rc_fallback_font_source_new ()),
			    warn_fallback);
  return rc_font_source_chain (rc_font_store_source (store), local, NULL);
}

/* Return the name of the file NAME in the cache directory of the
   client, in a new string.  */
static char *
cache_file_name (const char *name)
{
  return g_build_filename (g_get_user_cache_dir (), "remote-client", name,
			   NULL);
}

/* The function of the font chain when no font file of fontconfig has
   the hash of KEY.  A hash with fewer than RD_HASH_SIZE bytes means
   that the server could not read its font file.  */
static void
warn_fallback (const struct rc_font_key *key)
{
  if (key->nhash < RD_HASH_SIZE)
    {
      fprintf (stderr, RC_PROGRAM ": the server could not read a font "
	       "file, so the fallback font draws its glyphs\n");
      return;
    }
  char hex[2 * RD_HASH_SIZE + 1];
  rc_hash_to_hex (key->hash, hex);
  fprintf (stderr, RC_PROGRAM ": no font file has the hash %s (face "
	   "%lu), so the client asks the server for the file\n", hex,
	   (unsigned long) key->index);
}

/* Apply all messages from STREAM to RENDERER, and write the first
   frame to the file PNG.  Return the exit status.  The socket of
   STREAM blocks, so a wait comes only from a signal.  */
static int
render_to_file (struct rc_renderer *renderer, struct rc_stream *stream,
		const char *png)
{
  struct png_mode mode = { .renderer = renderer,
			   .stack = rc_stack_new (rc_frame_size, renderer) };
  struct rc_reader *reader = rc_reader_new (record_first_frame, &mode);
  enum read_result result;
  do
    result = read_chunk (reader, stream);
  while (result == READ_MORE || result == READ_WAIT);
  rc_reader_free (reader);
  rc_stream_close (stream);
  cairo_surface_t *surface
    = result == READ_ERROR ? NULL : compose_root (&mode);
  rc_stack_free (mode.stack);
  if (result == READ_ERROR)
    return 1;
  if (!surface)
    {
      fprintf (stderr, RC_PROGRAM ": the first frame does not exist\n");
      return 1;
    }
  cairo_status_t status = cairo_surface_write_to_png (surface, png);
  cairo_surface_destroy (surface);
  if (status != CAIRO_STATUS_SUCCESS)
    {
      fprintf (stderr, RC_PROGRAM ": %s: %s\n", png,
	       cairo_status_to_string (status));
      return 1;
    }
  return 0;
}

/* Return a new surface with the first root of MODE and its visible
   children, or NULL if the first root does not exist.  */
static cairo_surface_t *
compose_root (struct png_mode *mode)
{
  int width, height;
  if (!mode->have_first
      || !rc_frame_size (mode->renderer, mode->first_frame, &width,
			 &height))
    return NULL;
  cairo_surface_t *surface
    = cairo_image_surface_create (CAIRO_FORMAT_RGB24, width, height);
  cairo_t *cr = cairo_create (surface);
  rc_compose (cr, mode->stack, mode->first_frame, rc_frame_surface_of,
	      mode->renderer);
  cairo_destroy (cr);
  return surface;
}

/* The function of the reader of the mode --render-to.  DATA is the
   struct png_mode.  Apply MESSAGE, keep the places of the frames, and
   record the first root.  */
static void
record_first_frame (void *data, const struct rd_message *message)
{
  struct png_mode *mode = data;
  struct rc_change change = rc_apply (mode->renderer, message);
  if (message->type == RD_PLACE_FRAME)
    rc_stack_place (mode->stack, &message->u.place_frame);
  else if (change.kind == RC_FRAME_REMOVED)
    rc_stack_forget (mode->stack, change.frame);
  if (message->type == RD_DEFINE_FRAME && !mode->have_first
      && rc_stack_parent (mode->stack, message->u.define_frame.frame) == 0)
    {
      mode->first_frame = message->u.define_frame.frame;
      mode->have_first = true;
    }
}

/* Show the frames of RENDERER in windows, and apply the messages from
   STREAM to RENDERER.  Connect to PATH
   again after the loss of a connection with TIMEOUT.  Stop when a
   connection ends and no window is left, or when the user asks to
   close a window with no connection.  Return the exit status.  */
static int
show_frames (struct rc_renderer *renderer, struct rc_font_store *store,
	     struct rc_stream *stream, struct rc_connector connector,
	     int64_t timeout)
{
  struct window_mode mode = { .renderer = renderer, .store = store,
			      .connector = connector, .timeout = timeout,
			      .backoff = rc_backoff_new () };
  mode.view = rc_view_new (renderer, (struct rc_view_functions)
			   { close_frame, send_message, clipboard_changed,
			     &mode });
  open_connection (&mode, stream);
  mode.tick = g_timeout_add (rc_link_tick_interval (timeout), tick_link,
			     &mode);
  GNetworkMonitor *monitor = g_network_monitor_get_default ();
  gulong handler = g_signal_connect (monitor, "network-changed",
				     G_CALLBACK (network_changed), &mode);
  gtk_main ();
  g_signal_handler_disconnect (monitor, handler);
  g_source_remove (mode.tick);
  if (mode.retry)
    g_source_remove (mode.retry);
  close_connection (&mode);
  rc_view_free (mode.view);
  rd_chunks_free (&mode.clipboard);
  rd_chunk_queue_clear (&mode.clipboard_out);
  g_free (mode.clipboard_text);
  return exit_status (&mode);
}

/* Return the exit status of the mode MODE after its main loop: the
   status of its end-session message, if one came, or else 1 if the
   last connection had an error.  */
static int
exit_status (const struct window_mode *mode)
{
  return rc_exit_status (mode->ended, mode->end_reason, mode->failed);
}

/* Make STREAM the connection of MODE.  MODE must have no connection.
   Then it has no state of a connection, because a new mode has none,
   and close_connection removes it.  Send the scale of the view and the
   clipboard text to the new connection.  */
static void
open_connection (struct window_mode *mode, struct rc_stream *stream)
{
  g_assert (mode->connection == NULL);
  int fd = rc_stream_fd (stream);
  struct connection *connection = g_new (struct connection, 1);
  *connection = (struct connection)
    { .stream = stream, .reader = rc_reader_new (show_message, mode),
      .link = rc_link_new (now_ms (), mode->timeout) };
  fcntl (fd, F_SETFL, fcntl (fd, F_GETFL) | O_NONBLOCK);
  connection->watch = g_unix_fd_add (fd, G_IO_IN | G_IO_HUP | G_IO_ERR,
				     read_input, mode);
  mode->connection = connection;
  rc_view_send_scale (mode->view);
  rc_view_request_clipboard (mode->view);
}

/* Forget the state of MODE that belongs to one connection.  The
   function runs when a connection ends, so the next connection starts
   with no state of the old connection.  The server sends a font file
   only on the connection of its request, so forget the requests.  Drop
   a clipboard text that did not come complete, and forget the last
   clipboard text, so the new connection gets the clipboard text again.
   The image IDs of the server are valid for one connection, and the
   server sends each image again, so forget the images.  Forget the
   places of the frames, because the server places its frames again.
   The serial of a popup menu belongs to one connection, so drop the
   entries of a menu, and close the open menu with no choice.  A feature
   with state for one connection resets it here.  */
static void
reset_connection_state (struct window_mode *mode)
{
  rc_font_store_reset (mode->store);
  rc_renderer_forget_images (mode->renderer);
  rc_view_reset_places (mode->view);
  rd_chunks_free (&mode->clipboard);
  g_free (mode->clipboard_text);
  mode->clipboard_text = NULL;
  rc_menu_model_free (&mode->menus);
  rc_view_close_menu (mode->view);
}

/* Close the connection of MODE, which ended or is lost.  FAILED is
   true if the connection had an error.  With no window, stop the main
   loop.  Else show the loss, and connect again later.  */
static void
lose_connection (struct window_mode *mode, bool failed)
{
  close_connection (mode);
  mode->failed = failed;
  if (rc_view_window_count (mode->view) == 0)
    {
      gtk_main_quit ();
      return;
    }
  fprintf (stderr, RC_PROGRAM ": the connection is lost; "
	   "the program connects again\n");
  rc_view_set_connected (mode->view, false);
  schedule_retry (mode);
}

/* Stop the program after the end-session message of MODE: close the
   connection, and stop the main loop, so the program closes its
   windows.  A session that does not exist is an error.  */
static void
end_session (struct window_mode *mode)
{
  close_connection (mode);
  if (exit_status (mode) != 0)
    fprintf (stderr, RC_PROGRAM ": the session does not exist\n");
  gtk_main_quit ();
}

/* Close the connection of MODE, if it has one, and forget its
   state.  */
static void
close_connection (struct window_mode *mode)
{
  struct connection *connection = mode->connection;
  if (!connection)
    return;
  if (connection->watch)
    g_source_remove (connection->watch);
  if (mode->clipboard_watch)
    g_source_remove (mode->clipboard_watch);
  mode->clipboard_watch = 0;
  rd_chunk_queue_clear (&mode->clipboard_out);
  rc_stream_close (connection->stream);
  rc_reader_free (connection->reader);
  g_free (connection);
  mode->connection = NULL;
  reset_connection_state (mode);
}

/* Connect MODE again after the next wait of its backoff.  */
static void
schedule_retry (struct window_mode *mode)
{
  mode->retry = g_timeout_add (rc_backoff_next (&mode->backoff),
			       retry_connect, mode);
}

/* The timer of the next connect.  DATA is the struct window_mode.
   Connect to the socket, or wait longer after a failure.  */
static gboolean
retry_connect (gpointer data)
{
  struct window_mode *mode = data;
  mode->retry = 0;
  struct rc_stream *stream = mode->connector.connect (mode->connector.data);
  if (!stream)
    schedule_retry (mode);
  else
    open_connection (mode, stream);
  return G_SOURCE_REMOVE;
}

/* The timer of the liveness.  DATA is the struct window_mode.  Send a
   ping, or lose the connection, as its link decides.  */
static gboolean
tick_link (gpointer data)
{
  struct window_mode *mode = data;
  struct connection *connection = mode->connection;
  if (!connection)
    return G_SOURCE_CONTINUE;
  if (connection->writes == WRITE_FAILED)
    {
      lose_connection (mode, true);
      return G_SOURCE_CONTINUE;
    }
  uint32_t serial;
  switch (rc_link_tick (&connection->link, now_ms (), &serial))
    {
    case RC_LINK_PING:
      send_on (connection, &(struct rd_message)
	       { .type = RD_PING, .u.ping = { .serial = serial } },
	       mode->timeout);
      break;
    case RC_LINK_LOST:
      lose_connection (mode, false);
      break;
    case RC_LINK_WAIT:
      break;
    }
  return G_SOURCE_CONTINUE;
}

/* The signal network-changed of the network monitor.  DATA is the
   struct window_mode.  Make the link of the connection send a ping
   at once.  */
static void
network_changed (GNetworkMonitor *monitor, gboolean available,
		 gpointer data)
{
  (void) monitor;
  (void) available;
  struct window_mode *mode = data;
  if (mode->connection)
    rc_link_note_network_change (&mode->connection->link);
}

/* The function of the reader of the mode with windows.  DATA is the
   struct window_mode.  Apply MESSAGE, and show its change.  Ask the
   server for the file of a font that has no face, keep the bytes
   of a font file, and give the place of a frame and a focus request
   to the view.  Give the messages of a popup menu to the menu model
   and to the view.  Record an end-session message: read_session stops
   the program after the chunk, because the reader still uses the
   connection.  */
static void
show_message (void *data, const struct rd_message *message)
{
  struct window_mode *mode = data;
  rc_view_update (mode->view, rc_apply (mode->renderer, message));
  if (message->type == RD_DEFINE_FONT)
    want_font (mode, &message->u.define_font);
  else if (message->type == RD_FONT_DATA)
    receive_font (mode, &message->u.font_data);
  else if (message->type == RD_CLIPBOARD_DATA)
    receive_clipboard (mode, message);
  else if (message->type == RD_PLACE_FRAME)
    rc_view_place (mode->view, &message->u.place_frame);
  else if (message->type == RD_FOCUS_FRAME)
    rc_view_focus (mode->view, message->u.focus_frame.frame);
  else if (message->type == RD_MENU_ITEM)
    rc_menu_add (&mode->menus, &message->u.menu_item);
  else if (message->type == RD_SHOW_MENU)
    show_menu (mode, &message->u.show_menu);
  else if (message->type == RD_HIDE_MENU)
    hide_menu (mode, &message->u.hide_menu);
  else if (message->type == RD_END_SESSION)
    note_end (mode, &message->u.end_session);
}

/* Record the first end-session message END of MODE.  */
static void
note_end (struct window_mode *mode, const struct rd_end_session *end)
{
  if (mode->ended)
    return;
  mode->ended = true;
  mode->end_reason = end->reason;
}

/* Show the popup menu of SHOW with the entries of its serial in the
   menu model of MODE.  The view sends the choice of the user.  */
static void
show_menu (struct window_mode *mode, const struct rd_show_menu *show)
{
  struct rc_menu *menu = rc_menu_show (&mode->menus, show->serial);
  rc_view_show_menu (mode->view, show, menu);
  rc_menu_free (menu);
}

/* Drop the entries of the menu of HIDE, and close the menu if it is
   open.  */
static void
hide_menu (struct window_mode *mode, const struct rd_hide_menu *hide)
{
  rc_menu_hide (&mode->menus, hide->serial);
  rc_view_hide_menu (mode->view, hide->serial);
}

/* Add the clipboard-data MESSAGE to the clipboard text of MODE that
   comes from the server.  Put a complete text on the clipboard of the
   desktop.  */
static void
receive_clipboard (struct window_mode *mode,
		   const struct rd_message *message)
{
  struct rd_chunks *chunks = &mode->clipboard;
  if (rd_chunks_add_message (chunks, message, RD_MAX_CLIPBOARD_SIZE)
      != RD_CHUNK_DONE)
    return;
  g_free (mode->clipboard_text);
  mode->clipboard_text = g_strndup ((const char *) chunks->bytes,
				    chunks->total);
  rc_view_set_clipboard (mode->view, (const char *) chunks->bytes,
			 chunks->total);
}

/* The function of the view for the TEXT of the clipboard of the
   desktop.  DATA is the struct window_mode.  Put a new text in the
   queue of the server, if the client has a connection.  The text
   replaces the rest of the text before it.  */
static void
clipboard_changed (void *data, const char *text)
{
  struct window_mode *mode = data;
  if (!text || !mode->connection
      || (mode->clipboard_text && strcmp (text, mode->clipboard_text) == 0))
    return;
  size_t size = strlen (text);
  if (size > RD_MAX_CLIPBOARD_SIZE
      || !rd_chunk_queue_set (&mode->clipboard_out,
			      (const unsigned char *) text, size))
    return;
  g_free (mode->clipboard_text);
  mode->clipboard_text = g_strdup (text);
  if (!mode->clipboard_watch)
    mode->clipboard_watch
      = g_unix_fd_add (rc_stream_fd (mode->connection->stream), G_IO_OUT,
		       send_clipboard, mode);
}

/* The function of the GTK main loop when the socket of the connection
   has room.  DATA is the struct window_mode.  Send the next message of
   the clipboard text, and stop at its end.  close_connection removes
   this watch, so the connection exists.  */
static gboolean
send_clipboard (gint fd, GIOCondition condition, gpointer data)
{
  (void) fd, (void) condition;
  struct window_mode *mode = data;
  struct rd_message message;
  if (rd_chunk_queue_next (&mode->clipboard_out, &message))
    send_on (mode->connection, &message, mode->timeout);
  if (rd_chunk_queue_pending_p (&mode->clipboard_out))
    return G_SOURCE_CONTINUE;
  mode->clipboard_watch = 0;
  return G_SOURCE_REMOVE;
}

/* Send a want-font message for the file of DEFINE, if the renderer of
   MODE has no face for it, and the store did not ask for it.  */
static void
want_font (struct window_mode *mode, const struct rd_define_font *define)
{
  struct rc_font_key key = { define->hash, define->nhash, define->index,
			     define->file_size };
  if (rc_renderer_has_font (mode->renderer, define->font)
      || !rc_font_store_want (mode->store, &key))
    return;
  struct rd_message message = { .type = RD_WANT_FONT,
				.u.want_font = { .nhash = RD_HASH_SIZE } };
  memcpy (message.u.want_font.hash, define->hash, RD_HASH_SIZE);
  send_on (mode->connection, &message, mode->timeout);
}

/* Give the bytes of DATA to the store of MODE.  The server defines the
   fonts of the file again after the last bytes, so the renderer finds
   the file then.  */
static void
receive_font (struct window_mode *mode, const struct rd_font_data *data)
{
  if (rc_font_store_receive (mode->store, data) == RC_FONT_REFUSED)
    fprintf (stderr, RC_PROGRAM ": a font file from the server is not "
	     "correct, so the client does not draw its glyphs\n");
}

/* The function of the GTK main loop for the connection FD.  DATA is
   the struct window_mode.  Read one chunk, so that the main loop can
   draw between chunks.  The main loop calls this function again while
   bytes are ready.  At the end of the connection, at an error, or
   after a failed write, lose the connection.  A write that failed
   because the server closed the connection is not an error: then read
   the bytes that came before the close, until the end.  The server
   can close after its last messages, for example while the client
   sends its scale.  After an end-session message, the program
   stops.  */
static gboolean
read_input (gint fd, GIOCondition condition, gpointer data)
{
  (void) fd;
  (void) condition;
  struct window_mode *mode = data;
  enum read_result result = read_session (mode);
  if (result == READ_SESSION_END)
    return G_SOURCE_REMOVE;
  if (result == READ_MORE)
    note_input (mode);
  enum write_state writes = mode->connection->writes;
  if ((result == READ_MORE && writes != WRITE_FAILED)
      || (result == READ_WAIT && writes == WRITE_OK))
    return G_SOURCE_CONTINUE;
  mode->connection->watch = 0;
  lose_connection (mode, result != READ_END || writes == WRITE_FAILED);
  return G_SOURCE_REMOVE;
}

/* Read one chunk from the connection of MODE, and give it to the
   reader.  If the chunk has an end-session message, stop the program,
   and return READ_SESSION_END.  The watch of the connection calls this
   function, and stops after READ_SESSION_END.  */
static enum read_result
read_session (struct window_mode *mode)
{
  enum read_result result = read_chunk (mode->connection->reader,
					mode->connection->stream);
  if (!mode->ended)
    return result;
  mode->connection->watch = 0;
  end_session (mode);
  return READ_SESSION_END;
}

/* Record that bytes came on the connection of MODE.  After the first
   bytes of a connection, the connection works: show that, and start
   the backoff again.  */
static void
note_input (struct window_mode *mode)
{
  struct connection *connection = mode->connection;
  rc_link_note_input (&connection->link, now_ms ());
  if (connection->heard)
    return;
  connection->heard = true;
  rc_backoff_reset (&mode->backoff);
  rc_view_set_connected (mode->view, true);
}

/* The function of the view when the user asks to close the window of
   FRAME.  DATA is the struct window_mode.  With a connection, ask the
   server to close FRAME: the server deletes the frame, and then the
   view removes the window.  With no connection, the server cannot
   answer, so stop the program.  The session stays on the server.  */
static void
close_frame (void *data, uint32_t frame)
{
  struct window_mode *mode = data;
  if (mode->connection)
    {
      struct rd_message message = { .type = RD_CLOSE_FRAME,
				    .u.close_frame = { .frame = frame } };
      send_on (mode->connection, &message, mode->timeout);
      return;
    }
  gtk_main_quit ();
}

/* The function of the view for each message of the input of the user.
   DATA is the struct window_mode.  Send MESSAGE to the server.  With
   no connection, drop MESSAGE.  */
static void
send_message (void *data, const struct rd_message *message)
{
  struct window_mode *mode = data;
  if (mode->connection)
    send_on (mode->connection, message, mode->timeout);
}

/* Send MESSAGE on CONNECTION, with a wait of at most LIMIT
   milliseconds.  After a failed write, report the error, and keep
   its cause in CONNECTION.  Do nothing after a failed write.  */
static void
send_on (struct connection *connection, const struct rd_message *message,
	 int64_t limit)
{
  if (connection->writes != WRITE_OK)
    return;
  size_t size = rd_encoded_size (message);
  unsigned char *bytes = g_malloc (size);
  rd_encode (message, bytes);
  connection->writes = write_all (connection->stream, bytes, size, limit);
  if (connection->writes != WRITE_OK)
    fprintf (stderr, RC_PROGRAM ": a write to the server failed\n");
  g_free (bytes);
}

/* Write the SIZE BYTES to STREAM, whose socket does not block.  When
   the stream cannot take more bytes now, wait until it can, but at
   most LIMIT milliseconds in all.  Return WRITE_OK, WRITE_CLOSED if
   the server closed the connection, or WRITE_FAILED on another error
   or after LIMIT.  An input message is small, so the wait is short on
   a live connection.  */
static enum write_state
write_all (struct rc_stream *stream, const unsigned char *bytes,
	   size_t size, int64_t limit)
{
  int64_t end = now_ms () + limit;
  while (size > 0)
    {
      ptrdiff_t n = rc_stream_write (stream, bytes, size);
      if (n == RC_STREAM_WAIT)
	{
	  int64_t left = end - now_ms ();
	  struct pollfd ready = { .fd = rc_stream_fd (stream),
				  .events = POLLOUT };
	  if (left <= 0 || poll (&ready, 1, left) == 0)
	    return WRITE_FAILED;
	  continue;
	}
      if (n == RC_STREAM_CLOSED)
	return WRITE_CLOSED;
      if (n < 0)
	return WRITE_FAILED;
      bytes += n;
      size -= n;
    }
  return WRITE_OK;
}

/* Read one chunk from STREAM, and give it to READER.  Write an error
   to the standard error output.  */
static enum read_result
read_chunk (struct rc_reader *reader, struct rc_stream *stream)
{
  unsigned char buffer[READ_SIZE];
  ptrdiff_t n = rc_stream_read (stream, buffer, sizeof buffer);
  if (n == 0)
    return READ_END;
  if (n == RC_STREAM_WAIT)
    return READ_WAIT;
  if (n < 0)
    {
      fprintf (stderr, RC_PROGRAM ": a read from the server failed\n");
      return READ_ERROR;
    }
  if (!rc_reader_feed (reader, buffer, n))
    {
      fprintf (stderr, RC_PROGRAM ": %s\n", rc_reader_error (reader));
      return READ_ERROR;
    }
  return READ_MORE;
}

/* The connector of a session socket: DATA is the name of the
   socket.  */
static struct rc_stream *
connect_socket (void *data)
{
  int fd = rc_connect_unix (data, false);
  return fd < 0 ? NULL : rc_stream_socket (fd);
}

/* Return the time of a monotonic clock in milliseconds.  */
static int64_t
now_ms (void)
{
  return g_get_monotonic_time () / 1000;
}

/* Return true if the argument TEXT is an option and not a socket.  A
   lone "-" is a socket.  */
static bool
option_text_p (const char *text)
{
  return text[0] == '-' && text[1];
}

/* Return the option of the argument TEXT, and put its joined value in
   *VALUE.  Exit with a usage error if TEXT is not an option.  */
static const struct rc_option *
find_option (const char *text, const char **value)
{
  const struct rc_option *option = rc_option_find (text, value);
  if (!option && strncmp (text, "--ssh=", 6) == 0)
    usage_error ("%s: write --ssh HOST, with a space", text);
  if (!option)
    usage_error ("%s: not an option", text);
  return option;
}

/* Print the help, and exit.  */
static void
print_help (void)
{
  rc_options_help (stdout);
  finish_output ();
}

/* Print the version, and exit.  */
static void
print_version (void)
{
  puts (RC_PROGRAM " " RC_VERSION);
  finish_output ();
}

/* Exit with the status 0, or 1 if the standard output has an error.  */
static void
finish_output (void)
{
  exit (fflush (stdout) == 0 ? 0 : 1);
}

/* Write the usage error FORMAT with its arguments, as printf, and a
   hint of --help, as emacsclient does.  Exit with the status 1.  */
static void
usage_error (const char *format, ...)
{
  va_list arguments;
  va_start (arguments, format);
  fputs (RC_PROGRAM ": ", stderr);
  vfprintf (stderr, format, arguments);
  fputs ("\nTry '" RC_PROGRAM " --help' for more information\n", stderr);
  va_end (arguments);
  exit (1);
}
