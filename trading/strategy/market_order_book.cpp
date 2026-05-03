/**
 * @file market_order_book.cpp
 * @brief 市场订单簿类的实现
 * 
 * @details 该文件实现了市场订单簿类，包括构造函数、析构函数、
 * 市场数据更新处理和订单簿状态转换为字符串表示等功能。
 * 实现了高效的订单簿维护和更新机制，支持订单的添加、修改、取消和成交处理。
 * 
 */

#include "market_order_book.h"

#include "trade_engine.h"

namespace Trading {
  /**
   * @brief 构造函数的实现
   * 
   * @details 初始化市场订单簿对象，设置证券ID和日志记录器，
   * 并初始化价格级别和订单对象的内存池。内存池的大小分别由
   * ME_MAX_PRICE_LEVELS 和 ME_MAX_ORDER_IDS 常量决定。
   * 
   * @param ticker_id 证券标识符，用于唯一标识该订单簿所对应的证券
   * @param logger 日志记录器指针，用于记录订单簿的操作和状态变化
   */
  MarketOrderBook::MarketOrderBook(TickerId ticker_id, Logger *logger)
      : ticker_id_(ticker_id), orders_at_price_pool_(ME_MAX_PRICE_LEVELS), order_pool_(ME_MAX_ORDER_IDS), logger_(logger) {
  }

  /**
   * @brief 析构函数的实现
   * 
   * @details 清理订单簿资源，包括记录最终状态到日志，
   * 并释放相关指针和内存。具体操作包括：
   * 1. 将当前订单簿状态记录到日志
   * 2. 重置交易引擎指针
   * 3. 重置买入和卖出侧的最佳价格级别指针
   * 4. 清空订单ID到订单对象的映射
   */
  MarketOrderBook::~MarketOrderBook() {
    logger_->log("%:% %() % OrderBook\n%\n", __FILE__, __LINE__, __FUNCTION__,
                 Common::getCurrentTimeStr(&time_str_), toString(false, true));

    trade_engine_ = nullptr;
    bids_by_price_ = asks_by_price_ = nullptr;
    oid_to_order_.fill(nullptr);
  }

  /**
   * @brief 处理市场数据更新并更新限价订单簿
   * 
   * @details 根据市场更新类型（添加、修改、取消、成交等）处理订单簿的变化，
   * 并在必要时更新最佳买卖盘口（BBO）信息。具体处理逻辑如下：
   * - 添加（ADD）：创建新的订单对象并添加到订单簿中
   * - 修改（MODIFY）：更新现有订单的数量
   * - 取消（CANCEL）：从订单簿中移除指定的订单
   * - 成交（TRADE）：通知交易引擎成交发生
   * - 清除（CLEAR）：清除整个订单簿并释放相关内存
   * 
   * 处理完成后，会更新BBO信息（如果需要），记录日志，并通知交易引擎订单簿已更新。
   * 
   * @param market_update 市场更新数据指针，包含更新类型、订单ID、侧向、价格和数量等信息
   */
  auto MarketOrderBook::onMarketUpdate(const Exchange::MEMarketUpdate *market_update) noexcept -> void {
    const auto bid_updated = (bids_by_price_ && market_update->side_ == Side::BUY && market_update->price_ >= bids_by_price_->price_);
    const auto ask_updated = (asks_by_price_ && market_update->side_ == Side::SELL && market_update->price_ <= asks_by_price_->price_);

    switch (market_update->type_) {
      case Exchange::MarketUpdateType::ADD: {
        auto order = order_pool_.allocate(market_update->order_id_, market_update->side_, market_update->price_,
                                          market_update->qty_, market_update->priority_, nullptr, nullptr);
        START_MEASURE(Trading_MarketOrderBook_addOrder);
        addOrder(order);
        END_MEASURE(Trading_MarketOrderBook_addOrder, (*logger_));
      }
        break;
      case Exchange::MarketUpdateType::MODIFY: {
        auto order = oid_to_order_.at(market_update->order_id_);
        order->qty_ = market_update->qty_;
      }
        break;
      case Exchange::MarketUpdateType::CANCEL: {
        auto order = oid_to_order_.at(market_update->order_id_);
        START_MEASURE(Trading_MarketOrderBook_removeOrder);
        removeOrder(order);
        END_MEASURE(Trading_MarketOrderBook_removeOrder, (*logger_));
      }
        break;
      case Exchange::MarketUpdateType::TRADE: {
        trade_engine_->onTradeUpdate(market_update, this);
        return;
      }
        break;
      case Exchange::MarketUpdateType::CLEAR: { // Clear the full limit order book and deallocate MarketOrdersAtPrice and MarketOrder objects.
        for (auto &order: oid_to_order_) {
          if (order)
            order_pool_.deallocate(order);
        }
        oid_to_order_.fill(nullptr);

        if(bids_by_price_) {
          for(auto bid = bids_by_price_->next_entry_; bid != bids_by_price_; bid = bid->next_entry_)
            orders_at_price_pool_.deallocate(bid);
          orders_at_price_pool_.deallocate(bids_by_price_);
        }

        if(asks_by_price_) {
          for(auto ask = asks_by_price_->next_entry_; ask != asks_by_price_; ask = ask->next_entry_)
            orders_at_price_pool_.deallocate(ask);
          orders_at_price_pool_.deallocate(asks_by_price_);
        }

        bids_by_price_ = asks_by_price_ = nullptr;
      }
        break;
      case Exchange::MarketUpdateType::INVALID:
      case Exchange::MarketUpdateType::SNAPSHOT_START:
      case Exchange::MarketUpdateType::SNAPSHOT_END:
        break;
    }

    START_MEASURE(Trading_MarketOrderBook_updateBBO);
    updateBBO(bid_updated, ask_updated);
    END_MEASURE(Trading_MarketOrderBook_updateBBO, (*logger_));

    logger_->log("%:% %() % % %", __FILE__, __LINE__, __FUNCTION__,
                 Common::getCurrentTimeStr(&time_str_), market_update->toString(), bbo_.toString());

    trade_engine_->onOrderBookUpdate(market_update->ticker_id_, market_update->price_, market_update->side_, this);
  }

  /**
   * @brief 将订单簿状态转换为字符串表示
   * 
   * @details 生成订单簿当前状态的文本表示，包括买入和卖出侧的所有价格级别。
   * 对于每个价格级别，显示其价格、总数量、订单数量以及双向链表中的前后价格级别信息。
   * 如果设置了 detailed 参数，还会显示每个订单的详细信息。
   * 如果设置了 validity_check 参数，会检查价格级别是否按照正确的顺序排列
   * （买入侧按价格降序，卖出侧按价格升序）。
   * 
   * @param detailed 是否显示详细信息，如果为 true，将显示每个订单的详细信息
   * @param validity_check 是否进行有效性检查，如果为 true，将检查价格级别是否按照正确的顺序排列
   * @return 订单簿状态的字符串表示
   */
  auto MarketOrderBook::toString(bool detailed, bool validity_check) const -> std::string {
    std::stringstream ss;
    std::string time_str;

    auto printer = [&](std::stringstream &ss, MarketOrdersAtPrice *itr, Side side, Price &last_price,
                       bool sanity_check) {
      char buf[4096];
      Qty qty = 0;
      size_t num_orders = 0;

      for (auto o_itr = itr->first_mkt_order_;; o_itr = o_itr->next_order_) {
        qty += o_itr->qty_;
        ++num_orders;
        if (o_itr->next_order_ == itr->first_mkt_order_)
          break;
      }
      sprintf(buf, " <px:%3s p:%3s n:%3s> %-3s @ %-5s(%-4s)",
              priceToString(itr->price_).c_str(), priceToString(itr->prev_entry_->price_).c_str(),
              priceToString(itr->next_entry_->price_).c_str(),
              priceToString(itr->price_).c_str(), qtyToString(qty).c_str(), std::to_string(num_orders).c_str());
      ss << buf;
      for (auto o_itr = itr->first_mkt_order_;; o_itr = o_itr->next_order_) {
        if (detailed) {
          sprintf(buf, "[oid:%s q:%s p:%s n:%s] ",
                  orderIdToString(o_itr->order_id_).c_str(), qtyToString(o_itr->qty_).c_str(),
                  orderIdToString(o_itr->prev_order_ ? o_itr->prev_order_->order_id_ : OrderId_INVALID).c_str(),
                  orderIdToString(o_itr->next_order_ ? o_itr->next_order_->order_id_ : OrderId_INVALID).c_str());
          ss << buf;
        }
        if (o_itr->next_order_ == itr->first_mkt_order_)
          break;
      }

      ss << std::endl;

      if (sanity_check) {
        if ((side == Side::SELL && last_price >= itr->price_) || (side == Side::BUY && last_price <= itr->price_)) {
          FATAL("Bids/Asks not sorted by ascending/descending prices last:" + priceToString(last_price) + " itr:" +
                itr->toString());
        }
        last_price = itr->price_;
      }
    };

    ss << "Ticker:" << tickerIdToString(ticker_id_) << std::endl;
    {
      auto ask_itr = asks_by_price_;
      auto last_ask_price = std::numeric_limits<Price>::min();
      for (size_t count = 0; ask_itr; ++count) {
        ss << "ASKS L:" << count << " => ";
        auto next_ask_itr = (ask_itr->next_entry_ == asks_by_price_ ? nullptr : ask_itr->next_entry_);
        printer(ss, ask_itr, Side::SELL, last_ask_price, validity_check);
        ask_itr = next_ask_itr;
      }
    }

    ss << std::endl << "                          X" << std::endl << std::endl;

    {
      auto bid_itr = bids_by_price_;
      auto last_bid_price = std::numeric_limits<Price>::max();
      for (size_t count = 0; bid_itr; ++count) {
        ss << "BIDS L:" << count << " => ";
        auto next_bid_itr = (bid_itr->next_entry_ == bids_by_price_ ? nullptr : bid_itr->next_entry_);
        printer(ss, bid_itr, Side::BUY, last_bid_price, validity_check);
        bid_itr = next_bid_itr;
      }
    }

    return ss.str();
  }
}
