#ifndef UWEBSPIKE_H
#define UWEBSPIKE_H

#if defined(ESP32)
#define SDDS_WEBSPIKE_SYNC 1
#endif

#include "uPlainCommHandler.h"
#include "uWebServer.h"
#include "uMultask.h"
#include "uMemoryUtils.h"
#include <vector>
#if defined(ESP32)
#include <esp_netif.h>	// esp_netif_init(); no longer included by the Arduino core 3.x
#endif

#if SDDS_WEBSPIKE_SYNC
/**
 * @brief WebSocket events must be processed synchronously.
 * On RTOS-based platforms we therefore enqueue server events
 * for later handling in the main task context.
 * 
 * Elements in the queue are TwsEvent
 */
class TwsEvent {
		union{
			AwsFrameInfo awsInfo;
		} Farg;
		std::vector<uint8_t> Fdata;
	public:
		AwsEventType type;
		uint32_t clientId;

		TwsEvent() = default;

		TwsEvent(AsyncWebSocketClient *_client, AwsEventType _type, void* _arg, uint8_t *_data, size_t len){
			type = _type;
			if (type == WS_EVT_DATA){
				Farg.awsInfo = *(AwsFrameInfo*)_arg;
			}
			clientId = _client->id();
			Fdata.assign(_data, _data + len);
			Fdata.push_back(0);
		}

		uint8_t* data(){ return Fdata.data(); }
		size_t len() { return Fdata.size() - 1; }

		void* arg(){
			if (type == WS_EVT_DATA) return &Farg.awsInfo;
			return nullptr;
		}
};

/**
 * @brief Ringbuffer to enqueue server events
 * for later handling in the main task context.
 */
template <class T, int SIZE>
class TsyncedQueue{
		sdds::memUtils::TringBuffer<T,SIZE> Fq;
	public:
		TisrEvent SyncEvent;

		bool hasData(){ return !Fq.isEmpty(); }

		T read(){
			return Fq.read();
		}

		bool write(T* d){
			bool res = Fq.write(*d);
			SyncEvent.signal();
			return res;
		}
};

typedef TsyncedQueue<TwsEvent,10> TwebSpikeQ;

#endif

class TwebsocketPlainComm : public TplainCommHandler{
	public:
		using TplainCommHandler::TplainCommHandler;
};

/**
 * @brief One slot for a connected websocket client.
 *
 * The client is referenced by its id, never by pointer: AsyncWebSocket deletes
 * its client objects on its own (async task on ESP32), so a stored pointer can
 * dangle. All accesses go through the server, which looks the id up under its lock.
 */
class TwebSocketClientContext : public TstringStream{
  private:
    AsyncWebSocket* Fserver;
    uint32_t FclientId = 0;         // 0 = slot unused (AsyncWebSocket ids start at 1)
    uint32_t FlastActivity = 0;     // millis() of the last event from this client
    TwebsocketPlainComm FcommHandler;
  public:
    TwebSocketClientContext(TmenuHandle* _ds, TstringStreamBuffer& _buffer,
      AsyncWebSocket* _server)
      : TstringStream(&_buffer)
      , Fserver(_server)
      , FcommHandler(_ds,this)
    {
    }

    uint32_t clientId() { return FclientId; }
    bool isClient(uint32_t _id) { return inUse() && _id == FclientId; }
    bool inUse() { return FclientId != 0; }

    void touch() { FlastActivity = millis(); }
    uint32_t idleTime() { return millis() - FlastActivity; }

    void doOnDisconnect(){
      FcommHandler.shutdown();      // stop the plain comm handler from sending
      FclientId = 0;
    }

	bool connected(){
		return inUse() && Fserver->client(FclientId) != nullptr;
	}

    void sendMessage(const char* _msg){
		if (inUse()) Fserver->text(FclientId, _msg);
    }

    void doOnConnect(uint32_t _clientId){
      FclientId = _clientId;
      touch();
      FcommHandler.signal();
    }

    void handleMessage(const char* _msg, size_t _len){
		TsubStringRef msg(_msg,_len);
		FcommHandler.handleMessage(msg);
    }

    void flush() override { 
      sendMessage(data());
      TstringStream::clear();
    }
};

typedef TwebSocketClientContext* TpWebSocketClientContext;

class TwebSocket : public AsyncWebSocket{
  private:
    static const int MAX_CLIENTS = 4;

	//shared buffer for all clients, as we know we use it one at a time
    TmenuHandle* Fds;
    TstringStreamBuffer Fbuffer;
    TwebSocketClientContext* FclientContexts[MAX_CLIENTS];
#if SDDS_WEBSPIKE_SYNC
	TwebSpikeQ FmessageQ;
#endif

  public:
   void init(TwebServer& _server);
    // 
    TwebSocket(TmenuHandle& _ds, TwebServer& _server) 
      : AsyncWebSocket("/ws")
      , Fds(_ds)
    {
      for (auto i=0; i<MAX_CLIENTS; i++){ FclientContexts[i] = nullptr; }
      //init(_server);
      //Fbuffer = makeBuffer(1024);
#if SDDS_WEBSPIKE_SYNC
		on(FmessageQ.SyncEvent){ 
			onEventSynced();
		};
#endif
    }

  private:
    /* The server sends a websocket ping to a client that has been silent for this
     * long. A live browser answers it (even in a background tab); for a dead
     * connection (phone asleep, out of WiFi range) the unacknowledged ping makes
     * the TCP stack give up and the library reports a disconnect.
     */
    static const uint16_t KEEPALIVE_S = 10;
    /* A slot whose client has been silent for longer than this may be taken over
     * by a new client when all slots are in use. The browser sends "0" every
     * second and answers the keepalive pings, so a live client is never that quiet.
     */
    static const uint32_t STALE_MS = 30000;

    TpWebSocketClientContext findClientCtx(uint32_t _clientId){
      for (auto i=0; i<MAX_CLIENTS; i++){
        TwebSocketClientContext* ctx = FclientContexts[i];
        if (!ctx) continue;
        if (ctx->isClient(_clientId)){
          return ctx;
        }
      }
      return nullptr;
    }

	// free all slots whose client is no longer known to the server
	void closeIdleClients(){
		for (auto i=0; i<MAX_CLIENTS; i++){
			TwebSocketClientContext* ctx = FclientContexts[i];
			if (!ctx || !ctx->inUse()) continue;
			if (ctx->connected()) continue;
			ctx->doOnDisconnect();
		}
	}

	// the slot in use whose client has been silent the longest, if it is stale
	TpWebSocketClientContext findStaleClientCtx(){
		TpWebSocketClientContext res = nullptr;
		for (auto i=0; i<MAX_CLIENTS; i++){
			TwebSocketClientContext* ctx = FclientContexts[i];
			if (!ctx || !ctx->inUse()) continue;
			if (ctx->idleTime() <= STALE_MS) continue;
			if (!res || ctx->idleTime() > res->idleTime()) res = ctx;
		}
		return res;
	}

    TpWebSocketClientContext rejectClient(uint32_t _clientId, const char* _error){
      //Serial.println(_error);
      text(_clientId, _error);
      close(_clientId);
      return nullptr;
    }

    TpWebSocketClientContext allocateClientContext(uint32_t _clientId){
      for (auto i=0; i<MAX_CLIENTS; i++){
        TwebSocketClientContext* ctx = FclientContexts[i];

        //slot in context array available?
        if (!ctx) {
          ctx = new TwebSocketClientContext(Fds,Fbuffer,this);
          if (ctx == nullptr) return rejectClient(_clientId,"E 0 100 no memory");
          FclientContexts[i]=ctx;
          return ctx;
        };

        //if curr ctx is not used then reuse it
        if (!ctx->inUse()) return ctx;
      }

      //all slots in use: take over the one of a client that went silent
      auto ctx = findStaleClientCtx();
      if (ctx){
        close(ctx->clientId());
        ctx->doOnDisconnect();
        return ctx;
      }

      return rejectClient(_clientId,"E 0 100 maximum number of clients exeeded");
    }

	void doOnClientConnect(uint32_t _clientId){
		//Serial.printf("TwebSocket.onEvent client #%u connected\n", _clientId);

		closeIdleClients();

		if (findClientCtx(_clientId)) return;

		auto ctx = allocateClientContext(_clientId);
		if (ctx) ctx->doOnConnect(_clientId);
	}

    void doOnClientDisconnect(uint32_t _clientId){
		//Serial.printf("TwebSocket.onEvent client #%u disconnected\n", _clientId);
		TpWebSocketClientContext ctx = findClientCtx(_clientId);
		if (ctx) ctx->doOnDisconnect();
		closeIdleClients();
    }

    void handleWebSocketMessage(AsyncWebSocketClient *client, void *arg, uint8_t *data, size_t len) {
      //Serial.println("->handleWebSocketMessage");
      AwsFrameInfo *info = (AwsFrameInfo*)arg;
      if (info->final && info->index == 0 && info->len == len && info->opcode == WS_TEXT) {
		char* msg = (char*)data;
		if (*msg == '0')
			return;
#if !SDDS_WEBSPIKE_SYNC
		//fix this somewhen!!! msg[len] ist out of bounds!!!
		msg[len] = 0;
#endif
        auto ctx = findClientCtx(client->id());
        if (ctx) ctx->handleMessage(msg,len);
      }
    }

	void onEvent(AsyncWebSocketClient *client, AwsEventType type, void *arg, uint8_t *data, size_t len) {
        if (type != WS_EVT_CONNECT && type != WS_EVT_DISCONNECT){
          auto ctx = findClientCtx(client->id());
          if (ctx) ctx->touch();
        }
        switch (type) {
          case WS_EVT_CONNECT:
            doOnClientConnect(client->id());
            break;
          case WS_EVT_DISCONNECT:
            doOnClientDisconnect(client->id());
            break;
          case WS_EVT_DATA:
            handleWebSocketMessage(client, arg, data, len);
            break;
          case WS_EVT_PING:
			//Serial.println("PING");
			break;
          case WS_EVT_PONG:
			//Serial.println("PONG");
			break;
          case WS_EVT_ERROR:
			//Serial.println("ERROR");
			break;
      }
	}

#if SDDS_WEBSPIKE_SYNC
	void onEventSynced() {
		//Serial.print(" in syncEvent taskName= ");
		//Serial.println(pcTaskGetName( nullptr ));
		while(FmessageQ.hasData()){
			auto d = FmessageQ.read();
			/* AsyncWebSocket raises WS_EVT_DISCONNECT from the client's destructor,
			 * after removing it from its list: client(id) cannot find it any more.
			 */
			if (d.type == WS_EVT_DISCONNECT){
				doOnClientDisconnect(d.clientId);
				continue;
			}
			auto c = client(d.clientId);
			if (c){
				onEvent(c,d.type,d.arg(),d.data(),d.len());
			}
		}
	}
#endif

  public:
    void _onEvent(AsyncWebSocketClient *client, AwsEventType type, void *arg, uint8_t *data, size_t len) {
        if (!client) return;
        // set here, where the client is guaranteed to exist (not later in the queue)
        if (type == WS_EVT_CONNECT) client->keepAlivePeriod(KEEPALIVE_S);

#if SDDS_WEBSPIKE_SYNC
		//Serial.print(" in WebSocket.onEvent taskName= ");
    	//Serial.println(pcTaskGetName( nullptr ));
		TwsEvent ws(client,type,arg,data,len);
		FmessageQ.write(&ws);
#else
		onEvent(client,type,arg,data,len);
#endif
	}
};

class TwebSpike : public Tthread{
  private:
    TwebServer FwebServer;
    TwebSocket FwebSocket;

  public:
    TwebSpike(TmenuHandle& _ds) 
      : FwebServer(80)
      , FwebSocket(_ds,FwebServer)
    {

    }

    void begin();

    void execute(Tevent* _ev) override{
      /* 
      without the next line we got some strange errors and reboots in some cases:
          assert failed: tcpip_api_call IDF/components/lwip/lwip/src/api/tcpip.c:497 (Invalid mbox)
      */
	#if defined(ESP32)
		esp_netif_init();
	#elif defined(ESP8266)
		netif_init();
	#endif
      begin();
    }

};


#endif