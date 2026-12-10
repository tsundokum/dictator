/* Advertise every command-line target, but serve only the first one. */
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <stdio.h>

int main(int argc, char **argv) {
    if (argc < 2) return 1;
    Display *display = XOpenDisplay(NULL);
    if (!display) return 1;
    Window window = XCreateSimpleWindow(display, DefaultRootWindow(display), 0, 0, 1, 1, 0, 0, 0);
    Atom clipboard = XInternAtom(display, "CLIPBOARD", False);
    Atom targets[argc];
    targets[0] = XInternAtom(display, "TARGETS", False);
    XInternAtoms(display, argv + 1, argc - 1, False, targets + 1);
    Atom served = targets[1];
    if (argc > 2) {
        targets[1] = targets[2];
        targets[2] = served;
    }
    XSetSelectionOwner(display, clipboard, window, CurrentTime);
    if (XGetSelectionOwner(display, clipboard) != window) return 1;
    puts("ready");
    fflush(stdout);

    for (;;) {
        XEvent event;
        XNextEvent(display, &event);
        if (event.type == SelectionClear) return 0;
        if (event.type != SelectionRequest) continue;
        XSelectionRequestEvent req = event.xselectionrequest;
        Atom property = req.property ? req.property : req.target;
        if (req.target == targets[0]) {
            XChangeProperty(display, req.requestor, property, XA_ATOM, 32, PropModeReplace,
                            (unsigned char *)targets, argc);
        } else if (req.target == served) {
            const unsigned char text[] = "original Ж";
            XChangeProperty(display, req.requestor, property, req.target, 8, PropModeReplace,
                            text, sizeof(text) - 1);
        } else {
            property = None;
        }
        XEvent reply = {.xselection = {.type = SelectionNotify, .requestor = req.requestor,
            .selection = req.selection, .target = req.target, .property = property, .time = req.time}};
        XSendEvent(display, req.requestor, False, 0, &reply);
        XFlush(display);
    }
}
