from contextlib import closing
import logging
import os
import sys
import tempfile

if sys.version_info >= (3, 0):
    _is_py3 = True
    from urllib.request import build_opener, ContentTooShortError
else:
    _is_py3 = False
    from urllib2 import build_opener
    from urllib import FancyURLopener


logger = logging.getLogger('glad.opener')


# ZM: 本地 spec 缓存。glad 每次生成都从 Khronos registry 在线拉 xml（gl.xml 约 2.7MB、vk.xml 更大），
# 在网络受限环境下会反复读超时把一次构建拖成十几分钟。这里增加一层磁盘缓存：
#   1. 优先命中 $GLAD_SPEC_CACHE（若设置）或 %LOCALAPPDATA%\glad-spec-cache 下的同名文件，命中即直接返回，零网络；
#   2. 未命中才走网络，成功后顺手写入缓存，下次构建不再联网。
# 缓存只按文件名区分（gl/wgl/vk/egl 等名字在 Khronos registry 内唯一），内容为官方 xml 原始字节。
# 放在 LOCALAPPDATA 而非 TEMP：临时目录会被清理，且部分环境下 TEMP 带会话后缀（如 Temp\2）不稳定。
def _default_spec_cache_dir():
    base = os.environ.get('LOCALAPPDATA') or tempfile.gettempdir()
    return os.path.join(base, 'glad-spec-cache')


_SPEC_CACHE_DIR = os.environ.get('GLAD_SPEC_CACHE') or _default_spec_cache_dir()

# 需要缓存的 Khronos registry 资产：spec xml + 三个平台头。
# 这些文件内容随上游发布而变、与本地环境无关，缓存不会造成陈旧构建问题。
_SPEC_CACHE_NAMES = frozenset((
    'gl.xml', 'wgl.xml', 'vk.xml', 'egl.xml', 'glx.xml',
    'khrplatform.h', 'vk_platform.h', 'eglplatform.h',
))


def _spec_cache_path(url):
    """返回该 url 在本地缓存中的路径；不属于缓存清单的返回 None。"""
    if not url.startswith('http'):
        return None
    name = url.rsplit('/', 1)[-1].split('?')[0]
    if name not in _SPEC_CACHE_NAMES:
        return None
    return os.path.join(_SPEC_CACHE_DIR, name)


def _spec_cache_lookup(url):
    """缓存命中则返回文件对象，否则返回 None。"""
    path = _spec_cache_path(url)
    if path is None or not os.path.isfile(path):
        return None
    try:
        # 极端情况：上次下载中断留下的空/截断文件不算命中
        if os.path.getsize(path) < 4096:
            logger.warning('cached spec too small, ignoring: \'%s\'', path)
            return None
        logger.info('using cached spec: \'%s\'', path)
        return open(path, 'rb')
    except OSError as exc:
        logger.warning('cached spec unreadable, falling back to network: %r', exc)
        return None


def _spec_cache_store(url, raw):
    """把下载到的原始字节写入缓存；失败不影响构建。"""
    path = _spec_cache_path(url)
    if path is None:
        return
    try:
        os.makedirs(_SPEC_CACHE_DIR, exist_ok=True)
        tmp = path + '.part'
        with open(tmp, 'wb') as f:
            f.write(raw)
        # 原子替换，避免并发/中断留下半截文件
        os.replace(tmp, path)
        logger.info('cached spec to: \'%s\' (%d bytes)', path, len(raw))
    except OSError as exc:
        logger.warning('failed to cache spec (ignored): %r', exc)


def build_urllib_opener(user_agent, *args, **kwargs):
    if _is_py3:
        return None

    class UrllibURLOpener(FancyURLopener):
        version = user_agent
    return UrllibURLOpener(*args, **kwargs)


def _urlretrieve_with_opener(opener, url, filename, data=None):
    if not _is_py3:
        raise SyntaxError('Only call this in Python 3 code.')

    # borrowed from the original implementation at urllib.request.urlretrieve.
    with closing(opener.open(url, data=data)) as src:
        headers = src.info()

        with open(filename, 'wb') as dest:
            result = filename, headers
            bs = 1024*8
            size = -1
            read = 0
            blocknum = 0
            if "content-length" in headers:
                size = int(headers["Content-Length"])

            while True:
                block = src.read(bs)
                if not block:
                    break
                read += len(block)
                dest.write(block)
                blocknum += 1

    if size >= 0 and read < size:
        raise ContentTooShortError(
            'retrieval incomplete: got only %i out of %i bytes'
            % (read, size), result)

    return result


class URLOpener(object):
    """
    Class to download/find Khronos related files, like
    the official specs and khrplatform.h.

    Can also be used to download files, exists mainly because of
    Python 2 and Python 3 incompatibilities.
    """
    def __init__(self, user_agent='Mozilla/5.0'):
        # the urllib2/urllib.request opener
        self.opener = build_opener()
        self.opener.addheaders = [('User-agent', user_agent)]

        # the urllib opener (Python 2 only)
        self.opener2 = build_urllib_opener(user_agent)

    def urlopen(self, url, data=None, *args, **kwargs):
        """
        Same as urllib2.urlopen or urllib.request.urlopen,
        the only difference is that it links to the internal opener.
        """
        logger.info('opening: \'%s\'', url)

        if data is None:
            # ZM: 命中本地缓存直接返回，彻底不联网
            cached = _spec_cache_lookup(url)
            if cached is not None:
                return cached

            # ZM: raw.githubusercontent.com 在部分网络下直连超时/挂起/读体中断，
            # 因此按「直连 → gh-proxy → ghproxy.net」顺序逐个尝试，任一成功即写入缓存。
            # spec xml 最大几 MB，单个源给 180s 读超时足够，失败则换下一个而不是原地重试。
            sources = [url]
            if url.startswith('https://raw.githubusercontent.com/'):
                sources += ['https://gh-proxy.com/' + url, 'https://ghproxy.net/' + url]

            last_exc = None
            raw = None
            for source in sources:
                try:
                    logger.info('downloading: \'%s\'', source)
                    resp = self.opener.open(source, timeout=180)
                    try:
                        raw = resp.read()
                    finally:
                        try:
                            resp.close()
                        except Exception:
                            pass
                    if not raw:
                        raise IOError('empty response from %r' % source)
                    break
                except Exception as exc:
                    last_exc = exc
                    logger.warning('download failed via %r: %r', source, exc)
            else:
                raise last_exc

            # ZM: 读完即缓存（spec xml 小则几十 KB、大则几 MB，一次读入内存可接受）
            _spec_cache_store(url, raw)
            from io import BytesIO
            return BytesIO(raw)

        return self.opener.open(url, data)

    def urlretrieve(self, url, filename, data=None):
        """
        Similar to urllib.urlretrieve or urllib.request.urlretrieve
        only that *filname* is required.

        :param url: URL to download.
        :param filename: Filename to save the content to.
        :param data: Valid URL-encoded data.
        :return: Tuple containing path and headers.
        """
        logger.info('saving: \'%s\' to \'%s\'', url, filename)

        if _is_py3:
            return _urlretrieve_with_opener(self.opener, url, filename, data=data)

        return self.opener2.retrieve(url, filename, data=data)

    # just a singleton helper:
    _default = None

    @classmethod
    def default(cls):
        if cls._default is None:
            cls._default = cls()

        return cls._default
