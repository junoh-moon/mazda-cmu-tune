"""Stock boot videos used by the Zoom fast-start recipe.

All values are from the stock NA 74.00.324A root files; the recipes never ship
OEM bytes. TranLogo.ivf is truncated at its 24-frame (one second) boundary and
newLoopLogo.ivf is replaced by the stock plain LoopLogo.ivf.
"""
TRAN_ORIG_MD5 = 'f65c203f3ca52d8fcc03ad14aa040051'
TRAN_NEW_MD5 = 'c42f31743243f8171a0e1ba608bae16a'
TRAN_SIZE = 193480
NEWLOOP_ORIG_MD5 = 'e584358d54d53058c40c4044556f3a21'
LOOP_SRC = '/jci/resources/LoopLogo.ivf'
LOOP_SRC_MD5 = '8980b1c0c412bc4cf03ba57cc3b81829'
