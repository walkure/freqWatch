#!/usr/bin/python3

# apt install python3-aiohttp python3-serial-asyncio
# pip install aiomqtt   (Debianパッケージが無いのでpipで入れる)
import asyncio,serial_asyncio,aiohttp,aiomqtt
import json,logging,sys,time

place = 'tokyo'
ttyDev = '/dev/ttyAMA0'

# power/freq/<place> にQoS1・retain=trueでpublishする。
# topic/payload/QoSの契約はESP8266側実装(firm/ESP8266/src/MqttUplink.cpp)と共通。
mqttBrokerHost = 'example.com'  # ブローカーのWireGuardトンネルIP。トンネル自体はホスト側で確立済みである前提
mqttBrokerPort = 1883
mqttUsername = None
mqttPassword = None
# ESP8266側は "freq-"+place をclientIdに使うため、同一placeでもセッション衝突しないよう別プレフィックスにする
mqttClientId = 'freq-avr-' + place
mqttTopic = 'power/freq/' + place
mqttReconnectInterval = 5  # sec

# サーバ障害中などで無効化したい場合はambientWriteKeyを空文字にする
ambientWriteKey = 'HOGEHOGE'
ambientChannelId = 114514
ambientDataId = 'd1'

class ACFreqWatcher(asyncio.Protocol):
    def __init__ (self,queue):
        self.__queue = queue

    def connection_made(self, transport):
        self.transport = transport
        logging.info('port opened :%s', transport)

    __data = b''

    def data_received(self, data):
        self.__data += data
        i = self.__data.find(b'\r\n')
        if i < 0:
            return
        chunk = self.__data[:i]
        self.__data = self.__data[i+2:]
        self.__freq_received(chunk.decode('us-ascii'))

    def __freq_received(self,data):
        freqs = data.split(" ")
        logging.debug("data received :%s",freqs)

        self.__queue.put_nowait({
                # 'ts'はpublish時刻ではなく本来の観測時刻(切断中に溜めた分もこの規約を維持)
                'freq': float(freqs[1]) / 10000.,
                'ts': int(time.time()),
            })

    def get_queue(self):
        return self.__queue

class ACFreqSender:
    __ambient_timeout = aiohttp.ClientTimeout(total=10)
    __last_ambient_sent = 0

    async def __send_ambient_async(self,session:aiohttp.ClientSession,freq:float) -> bool:
        if not ambientWriteKey:
            return False
        now = int(time.time())
        if now <= self.__last_ambient_sent + 30:
            return False
        self.__last_ambient_sent = now

        obj = {
                    'writeKey': ambientWriteKey,
                    'data':[
                        {ambientDataId: freq,}
                    ],
                }
        try:
            async with session.post('http://ambidata.io/api/v2/channels/{}/dataarray'.format(ambientChannelId),
                json=obj,timeout=self.__ambient_timeout) as res:
                res.raise_for_status()
                logging.debug("sent ambient :%s",obj)
                return True
        except Exception as e:
                logging.warning("HTTP(Ambient) Error:%s",repr(e))
                return False

    async def send_metric_from_queue_async(self,queue:asyncio.Queue) -> None:
        mqttClient = aiomqtt.Client(
            hostname=mqttBrokerHost,
            port=mqttBrokerPort,
            identifier=mqttClientId,
            username=mqttUsername,
            password=mqttPassword,
            clean_session=False,
        )

        # 発行に成功するまで先頭のサンプルを保持し、再接続後も同じ値を再送する(取りこぼし防止)
        pending = None
        async with aiohttp.ClientSession() as session:
            while True:
                try:
                    async with mqttClient:
                        logging.info("MQTT connected as %s",mqttClientId)
                        while True:
                            if pending is None:
                                pending = await queue.get()
                                # Ambientはベストエフォートなので、MQTT発行の成否とは切り離してfire-and-forget
                                asyncio.create_task(self.__send_ambient_async(session,pending['freq']))
                            payload = json.dumps({'t': pending['ts'], 'f': pending['freq']})
                            await mqttClient.publish(mqttTopic,payload,qos=1,retain=True)
                            queue.task_done()
                            pending = None
                except aiomqtt.MqttError as e:
                    logging.warning("MQTT Error:%s, reconnecting in %ds",repr(e),mqttReconnectInterval)
                    await asyncio.sleep(mqttReconnectInterval)

def main():
    if sys.platform == 'win32':
        # 既定のProactorEventLoopはadd_reader/add_writerが未実装で、aiomqttが内部で使うpaho-mqttの
        # ソケット監視がNotImplementedErrorになる。SelectorEventLoopを明示的に使う(Windowsでの動作確認用)。
        # asyncio.set_event_loop_policy()はPython 3.14で非推奨のため使わない。
        loop = asyncio.SelectorEventLoop()
        asyncio.set_event_loop(loop)
    else:
        loop = asyncio.get_event_loop()
    queue = asyncio.Queue()

    uartask = serial_asyncio.create_serial_connection(loop, lambda: ACFreqWatcher(queue), ttyDev, baudrate=9600)
    _,proto = loop.run_until_complete(uartask)
    sendertask = ACFreqSender().send_metric_from_queue_async(queue)
    loop.create_task(sendertask)
    loop.run_forever()
    loop.close()


if __name__ == '__main__':
    logger = logging.getLogger(__name__)
    fmt = "%(asctime)s %(levelname)s :%(message)s"
    logging.basicConfig(level=logging.INFO, format=fmt)
    main()
