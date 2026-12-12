#ifndef UI_OPT_POPUP_H
#define UI_OPT_POPUP_H

#define OPT_POPUP_MAX 24

void opt_popup_open(int tag, const char *title, const char *const *labels, int count, int cur_idx);
int  opt_popup_is_open(void);
int  opt_popup_tag(void);
void opt_popup_close(void);
void opt_popup_draw(void);
/* Handle BT_UP / BT_DOWN / BT_L1 / BT_R1 / BT_A / BT_B / BT_MENU.
 * Returns: 0 = still open, -1 = cancelled/closed, 1 = confirmed (*out_idx set). */
int  opt_popup_input(int bt, int *out_idx);

#endif /* UI_OPT_POPUP_H */
