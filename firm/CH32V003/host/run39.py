# Python 3.9・3.10用: tomllibの代わりにtomliを使わせて実行する(run.shがtomllibの無いときに使う)
#   run39.py script.py args...   /   run39.py -m module args...
import runpy, sys, tomli
sys.modules["tomllib"] = tomli
if sys.argv[1] == "-m":
    mod = sys.argv[2]
    sys.argv = [mod] + sys.argv[3:]
    runpy.run_module(mod, run_name="__main__", alter_sys=True)
else:
    sys.argv = sys.argv[1:]
    runpy.run_path(sys.argv[0], run_name="__main__")
